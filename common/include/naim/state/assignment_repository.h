#pragma once

#include <optional>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "naim/state/sqlite_store.h"

namespace naim {

class AssignmentRepository final {
 public:
  explicit AssignmentRepository(sqlite3* db);

  void ReplaceHostAssignments(const std::vector<HostAssignment>& assignments);
  void EnqueueHostAssignments(
      const std::vector<HostAssignment>& assignments,
      const std::string& supersede_reason);
  int EnsureHostAssignment(const HostAssignment& assignment);
  int SupersedeHostAssignmentsForPlane(
      const std::string& plane_name,
      const std::string& status_message);
  std::optional<HostAssignment> LoadHostAssignment(int assignment_id) const;
  std::optional<HostAssignment> LoadActiveTransferAssignment(
      const std::string& node_name, int assignment_id, int* cache_seconds = nullptr) const;
  std::vector<HostAssignment> LoadHostAssignments(
      const std::optional<std::string>& node_name,
      const std::optional<HostAssignmentStatus>& status,
      const std::optional<std::string>& plane_name) const;
  // A worker that updates `busy_plane` claims only runtime requests. It does
  // not claim the requests of this plane or service. A worker with a running
  // model download sets `download_allowed` to false.
  std::optional<HostAssignment>
  ClaimNextHostAssignment(const std::string &node_name,
                          bool control_only = false,
                          bool workspace_release_allowed = true,
                          const std::string &busy_plane = {},
                          bool download_allowed = true);
  bool UpdateHostAssignmentProgress(int assignment_id, const std::string& progress_json);
  bool RenewHostAssignmentLease(int assignment_id);
  bool TransitionClaimedHostAssignment(
      int assignment_id,
      HostAssignmentStatus status,
      const std::string& status_message);
  bool CompactCompletedProxyAssignmentPayload(int assignment_id);
  // The caller of a proxy request does not wait more: the row keeps neither
  // the request nor an answer that comes later.
  void AbandonProxyAssignment(int assignment_id, const std::string& reason);
  bool RetryFailedHostAssignment(
      int assignment_id, const std::string &status_message,
      const std::optional<std::string> &desired_state_json = std::nullopt);
  void UpdateHostAssignmentStatus(
      int assignment_id,
      HostAssignmentStatus status,
      const std::string& status_message);

 private:
  void InsertAssignment(const HostAssignment& assignment);
  static HostAssignment ReadHostAssignment(sqlite3_stmt* statement);

  sqlite3* db_;
};

}  // namespace naim
