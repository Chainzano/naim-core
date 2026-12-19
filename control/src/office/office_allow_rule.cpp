#include "naim/control/office/office_allow_rule.h"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

namespace naim::controller {

using nlohmann::json;

json OfficeAllowRule::Read(const json& body) {
  if (!body.is_object() || body.size() != 2 || !body.contains("tool") ||
      !body.at("tool").is_string() || !body.contains("arguments") ||
      !body.at("arguments").is_object()) {
    throw std::invalid_argument("the body is {tool, arguments}");
  }
  for (const auto& [name, values] : body.at("arguments").items()) {
    if (!values.is_array() || values.empty() ||
        !std::all_of(values.begin(), values.end(),
                     [](const json& value) { return value.is_string(); })) {
      throw std::invalid_argument("arguments." + name + " must be an array of strings");
    }
  }
  return Normalized(body);
}

bool OfficeAllowRule::Same(const json& left, const json& right) {
  return left.is_object() && right.is_object() && Normalized(left) == Normalized(right);
}

json OfficeAllowRule::Normalized(const json& rule) {
  json arguments = json::object();
  // items() refers to its object, so the object must outlive the loop.
  const json given = rule.value("arguments", json::object());
  for (const auto& [name, values] : given.items()) {
    arguments[name] = std::set<json>(values.begin(), values.end());
  }
  return {{"tool", rule.value("tool", json())}, {"arguments", std::move(arguments)}};
}

}  // namespace naim::controller
