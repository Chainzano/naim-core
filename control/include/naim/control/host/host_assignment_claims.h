#pragma once

#include <chrono>
#include <optional>
#include <string>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Gives a node its next assignment. The node has the lease of it from then on.
class HostAssignmentClaims final {
 public:
  // What the node can take now.
  struct Limits {
    bool control_only = false;
    bool workspace_release_allowed = true;
    std::string busy_plane;
    bool download_allowed = true;
  };

  explicit HostAssignmentClaims(std::string db_path);

  // Waits until the queue has an assignment for the node, or until the end of
  // `wait`. A deletion of model files that is no longer permitted fails here,
  // and the node does not get it.
  std::optional<naim::HostAssignment> ClaimNext(naim::ControllerStore& store,
                                                const std::string& node_name, const Limits& limits,
                                                std::chrono::milliseconds wait) const;

  // Puts an assignment that did not reach the node back into the queue. Opens
  // the database again, because the store of the caller can be the cause. Does not throw.
  void Return(const naim::HostAssignment& assignment, const std::string& reason) const noexcept;

 private:
  // False when the node must not delete the files now. The assignment then failed.
  static bool MayDelete(naim::ControllerStore& store, const naim::HostAssignment& assignment);

  std::string db_path_;
};

}  // namespace naim::controller
