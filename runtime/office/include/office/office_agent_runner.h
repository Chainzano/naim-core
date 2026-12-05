#pragma once

#include <nlohmann/json.hpp>

#include "office/office_config.h"
#include "office/office_model.h"
#include "office/office_policy.h"
#include "office/office_store.h"

namespace naim::office {

// Runs the turns of one worker agent on one leased task. A turn is one model
// call with a JSON answer: messages, actions, and a status. The runner stops
// when the task is done or blocked, waits for an action or an answer, uses
// its turn budget, or loses the lease.
class OfficeAgentRunner final {
 public:
  OfficeAgentRunner(OfficeStore& store, OfficeModel& model, const OfficeConfig& config,
                    const OfficePolicy& policy);

  void Run(const OfficeLease& lease);

  static constexpr int kMaxMessagesPerTurn = 5;
  static constexpr int kMaxActionsPerTurn = 5;

 private:
  nlohmann::json BuildMessages(const nlohmann::json& task, const std::string& agent_id,
                               const nlohmann::json& role, const nlohmann::json& goal,
                               const nlohmann::json& mailbox,
                               const nlohmann::json& actions) const;
  std::string ToolList(const nlohmann::json& role_tools) const;

  OfficeStore& store_;
  OfficeModel& model_;
  const OfficeConfig& config_;
  const OfficePolicy& policy_;
};

}  // namespace naim::office
