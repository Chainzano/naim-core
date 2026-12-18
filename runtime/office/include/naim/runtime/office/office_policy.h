#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/runtime/office/office_config.h"

namespace naim::office {

// The effect rules of the office. `read`, `internal` and `knowledge_write`
// actions run automatically. An `external` action runs at once when an
// `office.policies.external.allow` rule permits it. Each other `external` and
// each `dangerous` action goes to the assessor of the orchestrator, which
// runs it, gives it to the user for approval or refuses it.
class OfficePolicy final {
 public:
  struct Decision {
    // approved, refused or checking.
    std::string state;
    std::string effect;
    std::string reason;
    std::string policy;
  };

  explicit OfficePolicy(const OfficeConfig& config);

  // `role_tools` are the tools of the role of the agent.
  Decision Decide(const nlohmann::json& role_tools, const std::string& tool,
                  const nlohmann::json& arguments) const;

  // The `office.policies.dangerous.allow` entry that approves a dangerous
  // action after the orchestrator check, or nullopt when the user must
  // approve it.
  std::optional<std::string> DangerousRule(const std::string& tool,
                                           const nlohmann::json& arguments) const;

 private:
  static bool RuleMatches(const OfficeConfig::AllowRule& rule, const nlohmann::json& arguments);

  const OfficeConfig& config_;
};

}  // namespace naim::office
