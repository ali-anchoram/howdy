#ifndef HOWDY_FACE_TEMPLATES_HH
#define HOWDY_FACE_TEMPLATES_HH

#include <array>
#include <cmath>
#include <stdexcept>
#include <vector>
#include <json-c/json.h>

namespace howdy {
using FaceTemplate = std::array<double, 128>;

inline auto load_templates(json_object *root) -> std::vector<FaceTemplate> {
  if (!json_object_is_type(root, json_type_array)) {
    throw std::runtime_error("Invalid face enrollment");
  }
  std::vector<FaceTemplate> result;
  for (size_t model = 0; model < json_object_array_length(root); ++model) {
    json_object *data = nullptr;
    if (!json_object_object_get_ex(json_object_array_get_idx(root, model), "data", &data) ||
        !json_object_is_type(data, json_type_array)) {
      throw std::runtime_error("Invalid face enrollment entry");
    }
    for (size_t index = 0; index < json_object_array_length(data); ++index) {
      const auto row = json_object_array_get_idx(data, index);
      FaceTemplate embedding;
      if (!json_object_is_type(row, json_type_array) ||
          json_object_array_length(row) != embedding.size()) {
        throw std::runtime_error("Invalid face embedding size");
      }
      for (size_t i = 0; i < embedding.size(); ++i) {
        const auto element = json_object_array_get_idx(row, i);
        if (!json_object_is_type(element, json_type_double) &&
            !json_object_is_type(element, json_type_int)) {
          throw std::runtime_error("Invalid face embedding value");
        }
        embedding[i] = json_object_get_double(element);
        if (!std::isfinite(embedding[i])) {
          throw std::runtime_error("Nonfinite face embedding value");
        }
      }
      result.push_back(embedding);
    }
  }
  return result;
}

template <typename Descriptor>
inline bool matches(const Descriptor &descriptor, const FaceTemplate &enrolled,
                    double squared_threshold) {
  double distance = 0;
  for (size_t i = 0; i < enrolled.size(); ++i) {
    const double delta = descriptor(i) - enrolled[i];
    distance += delta * delta;
  }
  return distance > 0 && distance < squared_threshold;
}
}

#endif
