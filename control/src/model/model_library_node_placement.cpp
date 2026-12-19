#include "naim/control/model/model_library_node_placement.h"

#include <algorithm>

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_time_support.h"

namespace naim::controller {

namespace {

using nlohmann::json;

json ParseCapabilitiesJson(const std::string& capabilities_json) {
  if (capabilities_json.empty()) {
    return json::object();
  }
  const json parsed = json::parse(capabilities_json, nullptr, false);
  return parsed.is_discarded() ? json::object() : parsed;
}

std::uint64_t ReadNonNegativeCapacityBytes(
    const json& capabilities,
    const char* field_name) {
  if (!capabilities.contains(field_name)) {
    return 0;
  }
  const auto& value = capabilities.at(field_name);
  if (value.is_number_unsigned()) {
    return value.get<std::uint64_t>();
  }
  if (value.is_number_integer()) {
    return static_cast<std::uint64_t>(
        std::max<std::int64_t>(0, value.get<std::int64_t>()));
  }
  return 0;
}

}  // namespace

ModelLibraryNodeSummary ModelLibraryNodePlacement::BuildSummary(
    const naim::RegisteredHostRecord& host) {
  ModelLibraryNodeSummary summary;
  summary.node_name = host.node_name;
  summary.registration_state = host.registration_state;
  summary.session_state = host.session_state;
  summary.derived_role = host.derived_role;
  summary.role_reason = host.role_reason;
  summary.session_expires_at = host.session_expires_at;
  summary.last_heartbeat_at = host.last_heartbeat_at;
  summary.storage_role_enabled = host.storage_role_enabled;
  const json capabilities = ParseCapabilitiesJson(host.capabilities_json);
  if (capabilities.contains("storage_root") &&
      capabilities.at("storage_root").is_string()) {
    summary.storage_root = capabilities.at("storage_root").get<std::string>();
  }
  summary.storage_total_bytes =
      ReadNonNegativeCapacityBytes(capabilities, "storage_total_bytes");
  summary.storage_free_bytes =
      ReadNonNegativeCapacityBytes(capabilities, "storage_free_bytes");
  summary.has_storage_capacity = summary.storage_total_bytes > 0;
  return summary;
}

bool ModelLibraryNodePlacement::HasFreshSession(
    const ModelLibraryNodeSummary& summary,
    int maximum_heartbeat_age_seconds) {
  if (summary.registration_state != "registered" ||
      summary.session_state != "connected") {
    return false;
  }
  const std::string now = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  if (summary.session_expires_at.empty() || summary.session_expires_at < now) {
    return false;
  }
  const auto heartbeat_age =
      naim::controller::ControllerTimeSupport::HeartbeatAgeSeconds(
          summary.last_heartbeat_at);
  return heartbeat_age.has_value() && *heartbeat_age >= 0 &&
         *heartbeat_age <= maximum_heartbeat_age_seconds;
}

bool ModelLibraryNodePlacement::IsAvailableStorageCandidate(
    const ModelLibraryNodeSummary& summary,
    int maximum_heartbeat_age_seconds) {
  return HasFreshSession(summary, maximum_heartbeat_age_seconds) &&
         !summary.storage_root.empty() &&
         AllowsModelPlacementRole(
             summary.derived_role,
             summary.storage_role_enabled,
             false);
}

int ModelLibraryNodePlacement::StoragePreference(
    const ModelLibraryNodeSummary& summary) {
  if (summary.derived_role == "storage") {
    return 0;
  }
  if (summary.storage_role_enabled) {
    return 1;
  }
  if (summary.derived_role == "compute") {
    return 2;
  }
  return 3;
}

std::optional<ModelLibraryNodeSummary>
ModelLibraryNodePlacement::SelectPreferredStorageNode(
    std::vector<ModelLibraryNodeSummary> candidates,
    int maximum_heartbeat_age_seconds) {
  candidates.erase(
      std::remove_if(
          candidates.begin(),
          candidates.end(),
          [maximum_heartbeat_age_seconds](const auto& candidate) {
            return !IsAvailableStorageCandidate(
                candidate,
                maximum_heartbeat_age_seconds);
          }),
      candidates.end());
  if (candidates.empty()) {
    return std::nullopt;
  }
  std::sort(
      candidates.begin(),
      candidates.end(),
      [](const auto& left, const auto& right) {
        const int left_preference = StoragePreference(left);
        const int right_preference = StoragePreference(right);
        if (left_preference != right_preference) {
          return left_preference < right_preference;
        }
        if (left.has_storage_capacity != right.has_storage_capacity) {
          return left.has_storage_capacity;
        }
        if (left.storage_free_bytes != right.storage_free_bytes) {
          return left.storage_free_bytes > right.storage_free_bytes;
        }
        return left.node_name < right.node_name;
      });
  return candidates.front();
}

bool ModelLibraryNodePlacement::AllowsModelPlacementRole(
    const std::string& derived_role,
    bool storage_role_enabled,
    bool quantization_required) {
  if (quantization_required) {
    return derived_role == "compute";
  }
  return storage_role_enabled || derived_role == "compute" || derived_role == "storage";
}

bool ModelLibraryNodePlacement::PathBelongsToRoot(
    const std::filesystem::path& path,
    const std::filesystem::path& root) {
  const auto normalized_path = path.lexically_normal();
  const auto normalized_root = root.lexically_normal();
  if (normalized_path == normalized_root) {
    return true;
  }
  const std::string root_text = normalized_root.generic_string();
  const std::string path_text = normalized_path.generic_string();
  if (root_text.empty() || path_text.size() <= root_text.size()) {
    return false;
  }
  return path_text.rfind(root_text + "/", 0) == 0;
}

}  // namespace naim::controller
