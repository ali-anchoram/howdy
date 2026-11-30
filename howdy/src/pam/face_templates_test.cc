#include "face_templates.hh"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>

static void require(bool condition, const char *message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

static auto decode(const std::string &row) -> std::vector<howdy::FaceTemplate> {
  const std::string input = "[{\"id\":0,\"label\":\"existing enrollment\",\"data\":[[" + row + "]]}]";
  const std::unique_ptr<json_object, decltype(&json_object_put)> root(
      json_tokener_parse(input.c_str()), json_object_put);
  return howdy::load_templates(root.get());
}

int main() {
  std::string prefix;
  for (int i = 0; i < 127; ++i) prefix += "0,";
  const auto models = decode(prefix + "0.125");
  require(models.size() == 1, "existing enrollment did not load");
  require(!howdy::matches([&](size_t i) { return models.front()[i]; }, models.front(), .09),
          "identical descriptor must be rejected, as with the legacy matcher");
  auto probe = [&](size_t i) { return i == 127 ? .375 : 0.; };
  require(howdy::matches(probe, models.front(), .09), "in-range probe was rejected");
  require(!howdy::matches(probe, models.front(), .0625), "threshold must be exclusive");
  require(!howdy::matches(probe, models.front(), .04), "out-of-range probe was accepted");
  for (const auto &invalid : {std::string("0.125"), prefix + "\"0.125\"", prefix + "1e999"}) {
    try {
      decode(invalid);
      require(false, "malformed embedding was accepted");
    } catch (const std::runtime_error &) {
    }
  }
}
