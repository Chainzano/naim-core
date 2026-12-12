#include "office/office_policy.h"

#include <algorithm>

#include "office/office_reflection_catalog.h"

namespace naim::office {

OfficePolicy::OfficePolicy(const OfficeConfig& config) : config_(config) {}

bool OfficePolicy::RuleMatches(const OfficeConfig::AllowRule& rule,
                               const nlohmann::json& arguments) {
  for (const auto& [key, allowed] : rule.arguments) {
    if (!arguments.is_object() || !arguments.contains(key)) {
      return false;
    }
    const auto& value = arguments.at(key);
    const auto text = value.is_string() ? value.get<std::string>() : value.dump();
    if (std::find(allowed.begin(), allowed.end(), text) == allowed.end()) {
      return false;
    }
  }
  return true;
}

OfficePolicy::Decision OfficePolicy::Decide(const nlohmann::json& role_tools,
                                            const std::string& tool,
                                            const nlohmann::json& arguments) const {
  const auto found = config_.tools.find(tool);
  if (found == config_.tools.end()) {
    return {"refused", "unknown", "The office has no tool '" + tool + "'.", ""};
  }
  const auto& effect = found->second.effect;
  // Each role can read a part of a long result of its own task.
  const bool permitted =
      tool == OfficeReflectionCatalog::kResultPartTool ||
      (role_tools.is_array() &&
       std::any_of(role_tools.begin(), role_tools.end(),
                   [&](const nlohmann::json& item) { return item == tool; }));
  if (!permitted) {
    return {"refused", effect, "The role of the agent does not have the tool '" + tool + "'.",
            ""};
  }
  if (effect == "read" || effect == "internal" || effect == "knowledge_write") {
    return {"approved", effect, "", "automatic " + effect};
  }
  if (effect == "external") {
    for (std::size_t i = 0; i < config_.external_rules.size(); ++i) {
      const auto& rule = config_.external_rules[i];
      if (rule.tool == tool && RuleMatches(rule, arguments)) {
        return {"approved", effect, "",
                "office.policies.external.allow[" + std::to_string(i) + "]"};
      }
    }
    return {"refused", effect,
            "The orchestrator policies of this plane do not permit this action. "
            "Find another way or report the limit.",
            ""};
  }
  return {"checking", effect, "", ""};
}

std::optional<std::string> OfficePolicy::DangerousRule(const std::string& tool,
                                                       const nlohmann::json& arguments) const {
  for (std::size_t i = 0; i < config_.dangerous_rules.size(); ++i) {
    const auto& rule = config_.dangerous_rules[i];
    if (rule.tool == tool && RuleMatches(rule, arguments)) {
      return "office.policies.dangerous.allow[" + std::to_string(i) + "]";
    }
  }
  return std::nullopt;
}

}  // namespace naim::office
