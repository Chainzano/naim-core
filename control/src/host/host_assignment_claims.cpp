#include "naim/control/host/host_assignment_claims.h"

#include <exception>
#include <thread>
#include <utility>

#include "naim/control/model/model_library_service.h"

namespace naim::controller {

HostAssignmentClaims::HostAssignmentClaims(std::string db_path) : db_path_(std::move(db_path)) {}

std::optional<naim::HostAssignment> HostAssignmentClaims::ClaimNext(
    naim::ControllerStore& store, const std::string& node_name, const Limits& limits,
    std::chrono::milliseconds wait) const {
  const auto started_at = std::chrono::steady_clock::now();
  do {
    const auto assignment = store.ClaimNextHostAssignment(
        node_name, limits.control_only, limits.workspace_release_allowed, limits.busy_plane,
        limits.download_allowed);
    if (!assignment.has_value()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      continue;
    }
    try {
      if (assignment->assignment_type != "model-library-delete" || MayDelete(store, *assignment)) {
        return assignment;
      }
    } catch (const std::exception& error) {
      Return(*assignment, error.what());
      throw;
    }
  } while (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 started_at) < wait);
  return std::nullopt;
}

void HostAssignmentClaims::Return(const naim::HostAssignment& assignment,
                                  const std::string& reason) const noexcept {
  try {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    store.TransitionClaimedHostAssignment(
        assignment.id, naim::HostAssignmentStatus::Pending,
        "assignment claim response failed before delivery: " + reason);
  } catch (...) {
    // The lease of the assignment ends, and the next claim takes it again.
  }
}

bool HostAssignmentClaims::MayDelete(naim::ControllerStore& store,
                                     const naim::HostAssignment& assignment) {
  const auto refusal = ModelLibraryService::BeginRemoteDelete(store, assignment);
  if (!refusal.has_value()) {
    return true;
  }
  store.TransitionClaimedHostAssignment(assignment.id, naim::HostAssignmentStatus::Failed,
                                        *refusal);
  ModelLibraryService::ApplyRemoteDeleteResult(store, assignment, false, *refusal);
  return false;
}

}  // namespace naim::controller
