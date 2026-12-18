#pragma once

#include <cstddef>
#include <cstdint>

#include <nlohmann/json.hpp>

#include "naim/runtime/office/office_config.h"
#include "naim/runtime/office/office_model.h"
#include "naim/runtime/office/office_policy.h"
#include "naim/runtime/office/office_store.h"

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
  // fit shows its first part, `result_chars` and `next_offset`; the agent reads
  // the next parts with naim_result_part.
  static nlohmann::json ActionResults(const nlohmann::json& actions);
  // The newest turns of the task history that fit in kHistoryChars.
  static nlohmann::json RecentTurns(const nlohmann::json& history);

  static constexpr int kMaxMessagesPerTurn = 5;
  static constexpr int kMaxActionsPerTurn = 5;
  static constexpr std::size_t kActionResultsChars = 12000;
  static constexpr std::size_t kNewestResultChars = 8000;
  static constexpr std::size_t kMinResultChars = 200;
  static constexpr std::size_t kHistoryChars = 12000;
  // The office runs its own actions in seconds. The agent keeps its task
  // during this time, up to kOfficeActionWaitMs (less than a lease).
  static constexpr std::int64_t kOfficeActionWaitMs = 120000;
  static constexpr std::int64_t kOfficeActionPollMs = 250;
  // The reason of a refused part when a turn reads more than one part.
  static constexpr const char* kExtraPartReason = "Read one part in each turn.";
  // The text of a part result that the prompt does not show again.
  static constexpr const char* kOldPartText =
      "Not shown again: you read this part in an earlier turn. Use your notes.";

 private:
  nlohmann::json BuildMessages(const nlohmann::json& task, const nlohmann::json& agent,
                               const nlohmann::json& role, const nlohmann::json& goal,
                               const nlohmann::json& mailbox,
                               const nlohmann::json& actions) const;
  std::string ToolList(const nlohmann::json& role_tools) const;
  // Waits while the office runs the actions of the task. False when the
  // actions did not end in kOfficeActionWaitMs.
  bool WaitForOfficeActions(const std::string& task_id) const;

  OfficeStore& store_;
  OfficeModel& model_;
  const OfficeConfig& config_;
  const OfficePolicy& policy_;
};

}  // namespace naim::office
