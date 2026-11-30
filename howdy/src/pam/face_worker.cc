#include "face_networks.hh"
#include "face_templates.hh"
#include "main.hh"
#include "paths.hh"

#include <INIReader.h>
#include <dlib/image_processing/frontal_face_detector.h>
#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <string_view>
#include <sys/stat.h>
#include <sys/sysmacros.h>

namespace {
using Clock = std::chrono::steady_clock;
using namespace howdy;

struct File {
  int fd;
  ~File() { if (fd >= 0) close(fd); }
};

// The enrolled identity is only meaningful when unprivileged callers cannot
// substitute an enrollment. Check the opened descriptor, not a prior stat.
auto read_enrollment(std::string_view user) -> std::vector<FaceTemplate> {
  if (user.empty() || user.find('/') != user.npos) {
    throw std::runtime_error("Invalid enrollment name");
  }
  const std::string name = std::string(user) + ".dat";
  const File directory{open(USER_MODELS_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)};
  if (directory.fd < 0 && errno == ENOENT) return {};
  struct stat metadata{};
  if (fstat(directory.fd, &metadata) != 0 || metadata.st_uid != 0 || (metadata.st_mode & 022)) {
    throw std::runtime_error("Untrusted enrollment directory");
  }
  const File file{openat(directory.fd, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
  if (file.fd < 0 && errno == ENOENT) return {};
  constexpr size_t max_size = 1 << 20;
  if (fstat(file.fd, &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
      metadata.st_uid != 0 || (metadata.st_mode & 022) ||
      metadata.st_size < 0 || static_cast<size_t>(metadata.st_size) > max_size) {
    throw std::runtime_error("Untrusted enrollment file");
  }
  std::string input;
  input.reserve(static_cast<size_t>(metadata.st_size));
  char buffer[8192];
  for (;;) {
    const auto length = read(file.fd, buffer, sizeof buffer);
    if (length == 0) break;
    if (length < 0 && errno == EINTR) continue;
    if (length < 0 || input.size() + length > max_size) {
      throw std::runtime_error("Could not read enrollment");
    }
    input.append(buffer, length);
  }
  using Tokener = std::unique_ptr<json_tokener, decltype(&json_tokener_free)>;
  const Tokener tokener(json_tokener_new(), json_tokener_free);
  if (!tokener) throw std::bad_alloc();
  json_tokener_set_flags(tokener.get(), JSON_TOKENER_STRICT);
  const std::unique_ptr<json_object, decltype(&json_object_put)> root(
      json_tokener_parse_ex(tokener.get(), input.c_str(), input.size() + 1), json_object_put);
  if (json_tokener_get_error(tokener.get()) != json_tokener_success) {
    throw std::runtime_error("Malformed face enrollment");
  }
  return load_templates(root.get());
}

bool open_camera(cv::VideoCapture &camera, const INIReader &config) {
  const auto device = config.Get("video", "device_path", "");
  const std::unique_ptr<char, decltype(&free)> path(realpath(device.c_str(), nullptr), free);
  struct stat metadata{};
  if (!path || std::string_view(path.get()).substr(0, 10) != "/dev/video" ||
      stat(path.get(), &metadata) != 0 || !S_ISCHR(metadata.st_mode) ||
      major(metadata.st_rdev) != 81 || !camera.open(path.get(), cv::CAP_V4L2)) return false;
  const auto fps = config.GetInteger("video", "device_fps", 0);
  if (fps != 0) camera.set(cv::CAP_PROP_FPS, fps);
  const bool mjpeg = config.GetBoolean("video", "force_mjpeg", false);
  auto format = config.Get("video", "pixel_format", "");
  const bool raw = !format.empty();
  if (format.empty() && mjpeg) format = "MJPG";
  if (!format.empty()) {
    if (format.size() > 4) return false;
    format.resize(4, ' ');
    if (!camera.set(cv::CAP_PROP_FOURCC, cv::VideoWriter::fourcc(format[0], format[1], format[2], format[3]))) return false;
    if (raw && !camera.set(cv::CAP_PROP_CONVERT_RGB, 0)) return false;
  }
  const auto width = config.GetInteger("video", "frame_width", -1);
  const auto height = config.GetInteger("video", "frame_height", -1);
  if (width > 0) camera.set(cv::CAP_PROP_FRAME_WIDTH, width);
  if (height > 0) camera.set(cv::CAP_PROP_FRAME_HEIGHT, height);
  return camera.grab();
}

bool prepare_frame(const cv::Mat &frame, cv::Mat &gray, long black,
                   std::vector<uint16_t> &samples) {
  if (frame.type() == CV_8UC3) {
    cv::cvtColor(frame, gray, cv::COLOR_BGR2GRAY);
  } else if (frame.type() == CV_8UC1) {
    frame.copyTo(gray);
  } else if (frame.type() == CV_16UC1) {
    samples.clear();
    for (int y = 0; y < frame.rows; ++y) {
      const auto row = frame.ptr<uint16_t>(y);
      samples.insert(samples.end(), row, row + frame.cols);
    }
    const double pos = (samples.size() - 1) * .995;
    auto index = samples.begin() + static_cast<size_t>(pos);
    std::nth_element(samples.begin(), index, samples.end());
    const double high = index + 1 == samples.end() ? *index : *std::min_element(index + 1, samples.end());
    const double lower = std::max(0L, *index - black);
    const double upper = std::max(0.0, high - black);
    const double scale = 255 / std::max(1.0, lower + (pos - std::floor(pos)) * (upper - lower));
    gray.create(frame.size(), CV_8UC1);
    for (int y = 0; y < frame.rows; ++y) {
      const auto src = frame.ptr<uint16_t>(y);
      auto dst = gray.ptr<uint8_t>(y);
      for (int x = 0; x < frame.cols; ++x) {
        dst[x] = std::min(255.0, std::max(0L, src[x] - black) * scale);
      }
    }
  } else {
    return false;
  }
  return true;
}

auto rotation_for(long mode, size_t frame) -> int {
  if (mode == 3 || (mode == 1 && frame % 3 == 1) || (mode == 2 && frame % 2 == 0))
    return cv::ROTATE_90_COUNTERCLOCKWISE;
  if (mode == 4 || (mode == 1 && frame % 3 == 2) || (mode == 2 && frame % 2 == 1))
    return cv::ROTATE_90_CLOCKWISE;
  return -1;
}

auto scan(const INIReader &config, const std::vector<FaceTemplate> &enrollments) -> int {
  const auto certainty = config.GetReal("video", "certainty", 3.5) / 10;
  const auto dark_threshold = config.GetReal("video", "dark_threshold", 60);
  const auto max_height = config.GetReal("video", "max_height", 320);
  const auto rotate = config.GetInteger("video", "rotate", 0);
  const auto black = config.GetInteger("video", "raw_black_level", 0);
  const auto timeout = config.GetInteger("video", "timeout", 4);
  const auto exposure = config.GetInteger("video", "exposure", -1);
  if (!(certainty > 0 && certainty <= 1 && dark_threshold >= 0 && dark_threshold <= 100 &&
        max_height >= 1 && max_height <= 4096) ||
      rotate < 0 || rotate > 4 || black < 0 || black > 65535 ||
      timeout < 1 || timeout > 120) return ABORT;

  const std::string data_dir = DLIB_DATA_DIR;
  Recognizer recognizer;
  dlib::shape_predictor landmarks;
  dlib::deserialize(data_dir + "/dlib_face_recognition_resnet_model_v1.dat") >> recognizer;
  dlib::deserialize(data_dir + "/shape_predictor_5_face_landmarks.dat") >> landmarks;
  const bool use_cnn = config.GetBoolean("core", "use_cnn", false);
  auto hog = use_cnn ? dlib::frontal_face_detector{} : dlib::get_frontal_face_detector();
  std::unique_ptr<CnnDetector> cnn;
  if (use_cnn) {
    cnn = std::make_unique<CnnDetector>();
    dlib::deserialize(data_dir + "/mmod_human_face_detector.dat") >> *cnn;
  }
  cv::VideoCapture camera;
  if (!open_camera(camera, config)) return INVALID_DEVICE;
  const auto deadline = Clock::now() + std::chrono::seconds(timeout);
  const auto clahe = cv::createCLAHE(2.0, cv::Size(8, 8));
  cv::Mat frame, gray, equalized;
  std::vector<uint16_t> samples;
  dlib::array2d<unsigned char> detection;
  dlib::matrix<dlib::rgb_pixel> image, chip, cnn_image;
  bool lit = false;
  for (size_t n = 1; Clock::now() < deadline; ++n) {
    if (!camera.read(frame) || frame.empty() ||
        !prepare_frame(frame, gray, black, samples)) return INVALID_DEVICE;
    if (exposure != -1) {
      camera.set(cv::CAP_PROP_AUTO_EXPOSURE, 1);
      camera.set(cv::CAP_PROP_EXPOSURE, exposure);
    }
    clahe->apply(gray, equalized);
    size_t dark = 0;
    for (int y = 0; y < equalized.rows; ++y) {
      const auto row = equalized.ptr<uint8_t>(y);
      dark += std::count_if(row, row + gray.cols, [](auto value) { return value < 32; });
    }
    if (dark == equalized.total() ||
        dark * 100.0 / equalized.total() > dark_threshold) continue;
    lit = true;
    const bool color = frame.type() == CV_8UC3;
    if (!color) frame = gray;
    const auto height = rotate >= 2 ? gray.cols : gray.rows;
    const auto scale = static_cast<double>(max_height) / height;
    if (scale != 1) {
      cv::resize(frame, frame, {}, scale, scale, cv::INTER_AREA);
      cv::resize(equalized, equalized, {}, scale, scale, cv::INTER_AREA);
    }
    const auto rotation = rotation_for(rotate, n);
    if (rotation != -1) {
      cv::rotate(frame, frame, rotation);
      cv::rotate(equalized, equalized, rotation);
    }
    detection.set_size(equalized.rows, equalized.cols);
    for (int y = 0; y < equalized.rows; ++y)
      std::copy_n(equalized.ptr<uint8_t>(y), equalized.cols, &detection[y][0]);
    std::vector<dlib::rectangle> faces;
    if (cnn) {
      dlib::assign_image(cnn_image, detection);
      dlib::pyramid_down<2> pyramid;
      dlib::pyramid_up(cnn_image, pyramid);
      for (const auto &face : (*cnn)(cnn_image)) faces.push_back(pyramid.rect_down(face.rect));
    } else {
      dlib::pyramid_down<2> pyramid;
      dlib::pyramid_up(detection, pyramid);
      for (const auto &face : hog(detection)) faces.push_back(pyramid.rect_down(face));
    }
    if (faces.size() != 1) continue;
    image.set_size(frame.rows, frame.cols);
    for (int y = 0; y < frame.rows; ++y) {
      for (int x = 0; x < frame.cols; ++x) {
        if (color) {
          // Python dlib interpreted OpenCV BGR bytes as RGB during enrollment.
          const auto pixel = frame.ptr<cv::Vec3b>(y)[x];
          image(y, x) = dlib::rgb_pixel(pixel[0], pixel[1], pixel[2]);
        } else {
          const auto pixel = frame.ptr<uint8_t>(y)[x];
          image(y, x) = dlib::rgb_pixel(pixel, pixel, pixel);
        }
      }
    }
    dlib::extract_image_chip(image, dlib::get_face_chip_details(landmarks(image, faces.front()), 150, .25), chip);
    const auto encoding = recognizer(chip);
    if (Clock::now() >= deadline) return TIMEOUT_REACHED;
    for (const auto &known : enrollments)
      if (matches(encoding, known, certainty * certainty)) return EXIT_SUCCESS;
  }
  return lit ? TIMEOUT_REACHED : TOO_DARK;
}
}

int main(int argc, char **argv) {
  if (argc != 2) return ABORT;
  try {
    const INIReader config(CONFIG_FILE_PATH);
    if (config.ParseError() != 0 || config.Get("core", "matcher", "native") != "native") return ABORT;
    // Never silently bypass a configured extra check or change login recording.
    const auto stamps = config.Get("rubberstamps", "enabled", "false");
    if ((stamps != "false" && stamps != "no" && stamps != "off" && stamps != "0") ||
        config.GetBoolean("snapshots", "save_failed", false) ||
        config.GetBoolean("snapshots", "save_successful", false) ||
        config.Get("video", "recording_plugin", "opencv") != "opencv") {
      std::fputs("Native Howdy requires the OpenCV V4L2 recorder without rubberstamps or snapshots\n", stderr);
      return ABORT;
    }
    const auto enrollments = read_enrollment(argv[1]);
    if (enrollments.empty()) return NO_FACE_MODEL;
    return scan(config, enrollments);
  } catch (const std::exception &error) {
    std::fprintf(stderr, "Native Howdy: %s\n", error.what());
    return ABORT;
  }
}
