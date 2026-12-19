#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

struct ModelLibraryNodeSummary {
  std::string node_name;
  std::string registration_state;
  std::string session_state;
  std::string derived_role;
  std::string role_reason;
  std::string session_expires_at;
  std::string last_heartbeat_at;
  std::string storage_root;
  std::uint64_t storage_total_bytes = 0;
  std::uint64_t storage_free_bytes = 0;
  bool has_storage_capacity = false;
  bool storage_role_enabled = false;
};

class ModelLibraryNodePlacement final {
 public:
  static ModelLibraryNodeSummary BuildSummary(
      const naim::RegisteredHostRecord& host);
  static bool AllowsModelPlacementRole(
      const std::string& derived_role,
      bool storage_role_enabled,
      bool quantization_required);
  static bool HasFreshSession(
      const ModelLibraryNodeSummary& summary,
      int maximum_heartbeat_age_seconds = 180);
  static bool IsAvailableStorageCandidate(
      const ModelLibraryNodeSummary& summary,
      int maximum_heartbeat_age_seconds = 180);
  static int StoragePreference(const ModelLibraryNodeSummary& summary);
  static std::optional<ModelLibraryNodeSummary> SelectPreferredStorageNode(
      std::vector<ModelLibraryNodeSummary> candidates,
      int maximum_heartbeat_age_seconds = 180);
  static bool PathBelongsToRoot(
      const std::filesystem::path& path,
      const std::filesystem::path& root);
};

}  // namespace naim::controller
