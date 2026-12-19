#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// What the reports of a node about the assignment "model-training-run" do to
// its training job. A report of an older attempt changes nothing.
class TrainingAssignmentResults final {
 public:
  explicit TrainingAssignmentResults(naim::ControllerStore& store);

  // Stores the progress. A job that is stopping keeps its status until the node
  // reports the end.
  void RecordProgress(const naim::HostAssignment& assignment, const nlohmann::json& progress) const;
  void Complete(const naim::HostAssignment& assignment, const std::string& message) const;
  void Fail(const naim::HostAssignment& assignment, const std::string& message) const;

 private:
  // The job if `assignment` is its last attempt.
  std::optional<naim::ModelTrainingJobRecord> CurrentJob(
      const naim::HostAssignment& assignment) const;
  // A stopped job stays stopped.
  void Finish(const naim::HostAssignment& assignment, const std::string& status,
              const std::string& message) const;
  static void AppendEvents(const naim::ModelTrainingJobRecord& job, const std::string& kind,
                           const nlohmann::json& payload);

  naim::ControllerStore& store_;
};

}  // namespace naim::controller
