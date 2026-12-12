#pragma once

#include <cstddef>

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

  // The actions of a task with their results for the prompt, in the order of
  // creation. The newest results get the budget first, so that a large old
  // result cannot hide the result of the last action. A result that does not
  // fit comes in parts: `result_chars` is its size and `next_offset` the start
  // of the next part. `read` ({"action", "offset"} of the last turn, or null)
  // selects the part of one result.
  static nlohmann::json ActionResults(const nlohmann::json& actions, const nlohmann::json& read);
  // The newest turns of the task history that fit in kHistoryChars.
  static nlohmann::json RecentTurns(const nlohmann::json& history);
  // The part request of a turn: {"action", "offset"} when the turn names an
  // action of the task with a valid offset, else null.
  static nlohmann::json PartRequest(const nlohmann::json& turn, const nlohmann::json& actions);

  static constexpr int kMaxMessagesPerTurn = 5;
  static constexpr int kMaxActionsPerTurn = 5;
  static constexpr std::size_t kActionResultsChars = 12000;
  static constexpr std::size_t kNewestResultChars = 8000;
  static constexpr std::size_t kMinResultChars = 200;
  static constexpr std::size_t kHistoryChars = 12000;

 private:
  nlohmann::json BuildMessages(const nlohmann::json& task, const nlohmann::json& agent,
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
