#pragma once

#include <nlohmann/json.hpp>

namespace naim::controller {

// A rule of office.policies.dangerous.allow: the tool and, for each argument,
// its allowed values.
class OfficeAllowRule final {
 public:
  // Reads {tool, arguments} of a request. `arguments` is required: a rule
  // with no arguments allows each call of the tool. Throws
  // std::invalid_argument.
  static nlohmann::json Read(const nlohmann::json& body);

  // True when both rules allow the same calls: the order of the values and
  // repeated values have no effect.
  static bool Same(const nlohmann::json& left, const nlohmann::json& right);

 private:
  static nlohmann::json Normalized(const nlohmann::json& rule);
};

}  // namespace naim::controller
