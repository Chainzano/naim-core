#pragma once

#include <cstdint>
#include <string>

#include "naim/runtime/office/office_config.h"
#include "naim/runtime/office/office_store.h"

namespace naim::office {

// Makes the regular reflection goals of the office (`office.reflection`):
// the check of the Knowledge Vault structure and the check of the skills. A
// goal of a part comes when the plane has the module of the part, no goal of
// the part is open, and its interval passed since the last goal of the part.
// The tasks come with the goal, so the orchestrator does not plan it.
class OfficeReflection final {
 public:
  OfficeReflection(OfficeStore& store, const OfficeConfig& config);

  // Creates the due goals and cancels the open reflection goals older than
  // kMaxGoalAgeMs. Returns the number of new goals.
  int Tick();

  // The first goal of a part waits this time after the start of the office.
  static constexpr std::int64_t kFirstDelayMs = 10LL * 60 * 1000;
  // An open reflection goal older than this is cancelled. The usual
  // `limits.goal_max_age_seconds` does not apply to reflection goals: a skill
  // fix job can take longer.
  static constexpr std::int64_t kMaxGoalAgeMs = 2LL * 60 * 60 * 1000;

 private:
  // Cancels the open goal of `origin` when it is older than kMaxGoalAgeMs.
  void CancelStaleGoal(const std::string& origin);
  // True when no goal of `origin` is open and its interval passed (or, with
  // no goal yet, the first delay).
  bool Due(const std::string& origin, int interval_seconds) const;
  // Creates the goal of `origin` with its one task when it is due and the
  // open goal limit lets it. Returns true for a new goal.
  bool CreateIfDue(const std::string& origin, int interval_seconds, const std::string& text,
                   const nlohmann::json& task);
  static bool IsOpen(const nlohmann::json& goal);
  // The one task of a reflection goal, in the form of the given goal tasks.
  static nlohmann::json Task(const std::string& key, const std::string& title,
                             const std::string& goal, const std::string& acceptance,
                             const std::string& role);

  OfficeStore& store_;
  const OfficeConfig& config_;
  std::int64_t started_at_;
};

}  // namespace naim::office
