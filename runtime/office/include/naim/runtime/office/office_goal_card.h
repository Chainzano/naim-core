#pragma once

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/runtime/office/office_model.h"

namespace naim::office {

// Writes the card of a goal for the operator: a short title and a short
// summary in plain words. The office writes the card when the goal comes in;
// the time-card rack of the plane page shows it. The card is only a view of
// the goal: it changes no task and no result.
class OfficeGoalCard final {
 public:
  static constexpr int kMaxAttempts = 3;
  static constexpr std::int64_t kRetryMs = 30000;
  // A goal that waits longer for its card gets none: when goals come faster
  // than the model writes cards, the old cards would wait forever.
  static constexpr std::int64_t kMaxAgeMs = 3600000;
  // The text of the goal and of its tasks that the model reads.
  static constexpr std::size_t kMaxInputChars = 10000;
  static constexpr std::size_t kTitleChars = 80;
  static constexpr std::size_t kSummaryChars = 400;

  explicit OfficeGoalCard(OfficeModel& model);

  // `job`: {id, text, tasks: [{title, goal}]} of OfficeStore::NextCardJob.
  // Returns {title, summary}. Throws std::runtime_error when the answer is
  // not a card.
  nlohmann::json Write(const nlohmann::json& job) const;

  // The text that the model reads: the goal text and the tasks. A task text
  // with instructions before its data (a line that starts with "{") gives
  // only the data.
  static std::string Input(const nlohmann::json& job);
  // The structured output of the card turn.
  static nlohmann::json ResponseFormat();
  // Clips the texts. Throws std::runtime_error when the title is empty.
  static nlohmann::json Normalize(const nlohmann::json& answer);

 private:
  OfficeModel& model_;
};

}  // namespace naim::office
