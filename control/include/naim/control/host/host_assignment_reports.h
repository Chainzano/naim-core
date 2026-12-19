#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/settings/control_settings.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// What a report of a node does to its assignment, and to the plane, the vault,
// the model or the training job of the assignment. Each operation gives the
// payload for the node. `updated` is false when the node does not have the
// lease of the assignment any more.
class HostAssignmentReports final {
 public:
  HostAssignmentReports(std::string db_path, naim::ControllerStore& store,
                        const ControlSettings& settings);

  // `report` has the progress. With `control_poll` the node only asks if it may
  // continue, and with `lease_only` it only keeps the lease.
  nlohmann::json Progress(const naim::HostAssignment& assignment,
                          const nlohmann::json& report) const;
  nlohmann::json Applied(const naim::HostAssignment& assignment, const std::string& message) const;
  // With `retry` the assignment goes back into the queue.
  nlohmann::json Failed(const naim::HostAssignment& assignment, const std::string& message,
                        bool retry) const;

 private:
  bool MayContinue(const naim::HostAssignment& assignment, const nlohmann::json& report) const;
  // A training run that waits for its GPU keeps its place in the GPU budget.
  void RenewGpuLease(const naim::HostAssignment& assignment) const;
  // A plane has a generation when the last assignment of each node applied it.
  void RecordAppliedGeneration(const naim::HostAssignment& assignment) const;
  // A node can report the end of training work again after a lost answer.
  static bool IsAppliedTraining(const naim::HostAssignment& assignment);

  std::string db_path_;
  naim::ControllerStore& store_;
  const ControlSettings& settings_;
};

}  // namespace naim::controller
