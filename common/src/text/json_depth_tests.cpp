#include "naim/text/json_depth.h"

#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace {

using naim::JsonDepth;

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("json_depth_tests: " + message);
  }
}

std::string Lists(const std::size_t levels) {
  return std::string(levels, '[') + std::string(levels, ']');
}

}  // namespace

int json_depth_tests() {
  constexpr auto kMax = JsonDepth::kMaxLevels;
  for (const std::string start : {"", " \r\n\t", "\xEF\xBB\xBF"}) {
    Expect(!JsonDepth::IsTooDeep(start + Lists(kMax)), "refused a text at the limit");
    Expect(JsonDepth::IsTooDeep(start + Lists(kMax + 1)), "accepted a text above the limit");
  }
  // Each letter that JSON can have outside of a string.
  const std::string values = R"({"a\"]}\\":[true,false,null,-1.5E+10,2e-3,"]}",{}],"b":)";
  Expect(nlohmann::json::accept(values + "1}"), "the values are not JSON");
  Expect(!JsonDepth::IsTooDeep(values + Lists(kMax - 1) + "}"), "counted closed levels");
  Expect(JsonDepth::IsTooDeep(values + Lists(kMax) + "}"), "lost a level after the values");

  std::string wide = "[";
  for (int item = 0; item < 1000; ++item) {
    wide += R"({"a":[1]},)";
  }
  Expect(!JsonDepth::IsTooDeep(wide + "0]"), "a long list is not deep");
  Expect(!JsonDepth::IsTooDeep('"' + Lists(1000) + '"'), "counted the text of a string");
  for (const std::string bytes : {std::string(1, '\0'), std::string("\x80"), std::string("%PDF")}) {
    Expect(!JsonDepth::IsTooDeep(bytes + Lists(1000)), "binary data is not JSON");
  }
  Expect(!JsonDepth::IsTooDeep(""), "an empty text is not deep");
  return 0;
}
