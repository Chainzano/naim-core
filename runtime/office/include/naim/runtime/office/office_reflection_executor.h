#pragma once

#include <cstddef>
#include <cstdint>

#include <nlohmann/json.hpp>

#include "naim/runtime/office/office_reflection_tools.h"
#include "naim/runtime/office/office_store.h"

namespace naim::office {

// Runs the approved actions of the built-in reflection tools, one at a time.
// A knowledge scan without `after` continues at the cursor that the office
// keeps. A skill fix starts a job and then asks for the job until it ends.
class OfficeReflectionExecutor final {
 public:
  OfficeReflectionExecutor(OfficeStore& store, OfficeReflectionTools& tools);

  // Runs one step of an approved office action from NextOfficeAction().
  void Run(const nlohmann::json& action);

  // The meta key of the knowledge scan cursor.
  static constexpr const char* kScanCursorKey = "reflection_knowledge_cursor";
  // A scan reads up to this number of pages until a page has a record without
  // relations or catalog hints, so other pages cost the agent no turns.
  static constexpr int kScanPages = 10;
  // The time between two requests for the state of a skill fix job.
  static constexpr std::int64_t kJobPollMs = 10000;
  // A skill fix job that does not end in this time after its start fails
  // the action.
  static constexpr std::int64_t kJobWaitMs = 60LL * 60 * 1000;
  // The requests for a job state that can fail in a row (5 minutes).
  static constexpr int kMaxPollErrors = 30;
  // A step that cannot record its result runs again after this time, not
  // at each scheduler tick.
  static constexpr std::int64_t kRetryMs = 60000;
  // The largest part of naim_result_part, in bytes.
  static constexpr std::size_t kResultPartChars = 6000;
  // The parts of parts that naim_result_part follows to the source action.
  static constexpr int kMaxPartDepth = 4;

  // The part of a stored action result from `offset`: the text, its size and
  // the offset of the next part. A part starts at the first byte of a character.
  static nlohmann::json ResultPart(const nlohmann::json& result, std::size_t offset);

 private:
  void Step(const nlohmann::json& action);
  void RunSkillFix(const nlohmann::json& action);
  void RunResultPart(const nlohmann::json& action);
  void Fail(const std::string& id, const std::string& error);

  OfficeStore& store_;
  OfficeReflectionTools& tools_;
};

}  // namespace naim::office
