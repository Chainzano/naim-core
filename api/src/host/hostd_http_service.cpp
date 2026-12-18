#include "naim/api/host/hostd_http_service.h"
#include "naim/control/host/hostd_session_store.h"
#include "naim/runtime/training_publication_control.h"
#include "naim/security/host_session_protocol.h"

#include "naim/control/telemetry/telemetry_live_store.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "naim/control/infra/controller_action.h"

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/model/model_library_service.h"

#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_controller_checks.h"
#include "naim/control/training/training_native_artifacts.h"
#include "naim/control/training/training_progress_store.h"
#include "naim/control/training/training_uploads.h"
#include "naim/core/host_protocol_limits.h"
#include "naim/runtime/peer_image_policy.h"
#include "naim/runtime/runtime_status.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"
#include <mutex>

using nlohmann::json;

namespace {

constexpr std::uintmax_t kMaxModelArtifactChunkBytes = 4ULL * 1024ULL * 1024ULL;
constexpr std::uintmax_t kMaxPeerTransferChunkBytes = 64ULL * 1024ULL * 1024ULL;
constexpr int kPeerLinkFreshSeconds = 120;
constexpr int kTransferTicketTtlSeconds = 7200;
// One image goes in one stream; a slow LAN sends 10 GB in less than 30 minutes.
constexpr int kImageTransferTicketTtlSeconds = 1800;

std::string AssignmentJobId(const naim::HostAssignment& assignment) {
  const json payload = json::parse(assignment.desired_state_json, nullptr, false);
  return payload.is_object() ? payload.value("job_id", std::string{}) : std::string{};
}

void AppendTrainingProgressIfPossible(
    const naim::ModelTrainingJobRecord& job,
    const std::string& kind,
    const json& payload) {
  if (job.progress_store_path.empty()) {
    return;
  }
  naim::controller::TrainingProgressStore store(job.progress_store_path);
  store.Open();
  if (payload.contains("batch")) {
    if (!payload.at("batch").is_array() || payload.at("batch").size() > 200) throw std::runtime_error("invalid training progress batch");
    for (const auto& event : payload.at("batch")) {
      const auto event_kind = event.value("event_kind", std::string{});
      if (event_kind != "metric" && event_kind != "log" && event_kind != "event") throw std::runtime_error("invalid training progress kind");
      store.Append(event_kind, event);
    }
  } else {
    store.Append(kind, payload);
  }
}

void UpdateTrainingJobFromAssignmentProgress(
    naim::ControllerStore& store,
    const naim::HostAssignment& assignment,
    const json& body) {
  const std::string job_id = AssignmentJobId(assignment);
  if (job_id.empty()) {
    return;
  }
  auto job = store.LoadModelTrainingJob(job_id);
  if (!job.has_value()) {
    return;
  }
  for (const auto &other : store.LoadHostAssignments(
           job->node_name, std::nullopt, "training:" + job_id)) {
    if (other.assignment_type == "model-training-run" &&
        other.id > assignment.id)
      return;
  }
  if (job->status == "stopping" &&
      body.value("phase", std::string{}) != "stopped" &&
      body.value("phase", std::string{}) != "failed") {
    AppendTrainingProgressIfPossible(
        *job, body.value("event_kind", std::string("event")), body);
    return;
  }
  job->status =
      body.value("phase", std::string{}) == "stopped" ? "stopped" : "running";
  job->phase = body.value("phase", std::string("running"));
  job->error_message.clear();
  job->updated_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertModelTrainingJob(*job);
  AppendTrainingProgressIfPossible(
      *job,
      body.value("event_kind", std::string("event")),
      body);
}

void CompleteTrainingJobFromAssignment(
    naim::ControllerStore& store,
    const naim::HostAssignment& assignment,
    const std::string& status,
    const std::string& phase,
    const std::string& error_message) {
  const std::string job_id = AssignmentJobId(assignment);
  if (job_id.empty()) {
    return;
  }
  auto job = store.LoadModelTrainingJob(job_id);
  if (!job.has_value()) {
    return;
  }
  for (const auto &other : store.LoadHostAssignments(
           job->node_name, std::nullopt, "training:" + job_id)) {
    if (other.assignment_type == "model-training-run" &&
        other.id > assignment.id)
      return;
  }
  job->status = job->status == "stopped" ? "stopped" : status;
  job->phase = job->status == "stopped" ? "stopped" : phase;
  job->error_message = status == "failed" ? error_message : "";
  job->updated_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertModelTrainingJob(*job);
  AppendTrainingProgressIfPossible(
      *job,
      "event",
      json{{"phase", phase}, {"status", status}, {"message", error_message}});
}

bool StartsWithPathPrefix(const std::string& path, const std::string& prefix) {
  return path.rfind(prefix, 0) == 0;
}

bool IsSafeRelativePath(const std::string& value) {
  const std::filesystem::path normalized = std::filesystem::path(value).lexically_normal();
  const std::string text = normalized.generic_string();
  return !text.empty() && text != "." && text.front() != '/' &&
         text != ".." && text.rfind("../", 0) != 0;
}

struct HostInventorySummary {
  std::string storage_root;
  int gpu_count = 0;
  std::uint64_t total_memory_bytes = 0;
  std::uint64_t storage_total_bytes = 0;
  std::uint64_t storage_free_bytes = 0;
  bool has_storage_capacity = false;
};

std::optional<std::string> FindQueryStringValue(
    const HttpRequest& request,
    const std::string& key) {
  const auto it = request.query_params.find(key);
  if (it == request.query_params.end() || it->second.empty()) {
    return std::nullopt;
  }
  return it->second;
}

json ParseJsonBody(const HttpRequest& request) {
  if (request.body.empty()) {
    return json::object();
  }
  return json::parse(request.body);
}

bool SqlTimestampIsFresh(const HostdHttpSupport& support, const std::string& timestamp, int seconds) {
  if (timestamp.empty()) {
    return false;
  }
  const auto age = support.timestamp_age_seconds(timestamp);
  return age.has_value() && *age >= 0 && *age <= seconds;
}

bool SqlTimestampIsFuture(const HostdHttpSupport& support, const std::string& timestamp) {
  if (timestamp.empty()) {
    return false;
  }
  const auto age = support.timestamp_age_seconds(timestamp);
  return age.has_value() && *age <= 0;
}

std::string PeerLinkState(
    const HostdHttpSupport& support,
    const naim::HostPeerLinkRecord& link,
    const std::optional<naim::HostPeerLinkRecord>& reverse_link) {
  const bool fresh = SqlTimestampIsFresh(support, link.last_probe_at, kPeerLinkFreshSeconds) ||
                     SqlTimestampIsFresh(support, link.last_seen_at, kPeerLinkFreshSeconds);
  const bool reverse_fresh =
      reverse_link.has_value() &&
      (SqlTimestampIsFresh(support, reverse_link->last_probe_at, kPeerLinkFreshSeconds) ||
       SqlTimestampIsFresh(support, reverse_link->last_seen_at, kPeerLinkFreshSeconds));
  if (fresh && reverse_fresh && link.tcp_reachable && reverse_link->tcp_reachable) {
    return "direct";
  }
  if (fresh) {
    return "partial";
  }
  return "stale";
}

json BuildPeerLinkPayload(
    const HostdHttpSupport& support,
    const naim::HostPeerLinkRecord& link,
    const std::optional<naim::HostPeerLinkRecord>& reverse_link) {
  const std::string state = PeerLinkState(support, link, reverse_link);
  return json{
      {"observer_node_name", link.observer_node_name},
      {"peer_node_name", link.peer_node_name},
      {"peer_endpoint", link.peer_endpoint.empty() ? json(nullptr) : json(link.peer_endpoint)},
      {"local_interface", link.local_interface.empty() ? json(nullptr) : json(link.local_interface)},
      {"remote_address", link.remote_address.empty() ? json(nullptr) : json(link.remote_address)},
      {"seen_udp", link.seen_udp},
      {"tcp_reachable", link.tcp_reachable},
      {"same_lan", state == "direct"},
      {"state", state},
      {"rtt_ms", link.rtt_ms > 0 ? json(link.rtt_ms) : json(nullptr)},
      {"last_seen_at", link.last_seen_at.empty() ? json(nullptr) : json(link.last_seen_at)},
      {"last_probe_at", link.last_probe_at.empty() ? json(nullptr) : json(link.last_probe_at)},
      {"updated_at", link.updated_at.empty() ? json(nullptr) : json(link.updated_at)},
  };
}

void UpsertPeerLinksFromObservation(
    naim::ControllerStore* store,
    const naim::HostObservation& observation) {
  if (store == nullptr || observation.network_telemetry_json.empty()) {
    return;
  }
  const auto parsed =
      json::parse(observation.network_telemetry_json, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return;
  }
  const auto network = naim::DeserializeNetworkTelemetryJson(
      observation.network_telemetry_json);
  for (const auto& peer : network.peer_discovery) {
    if (peer.peer_node_name.empty() || peer.peer_node_name == observation.node_name) {
      continue;
    }
    naim::HostPeerLinkRecord link;
    link.observer_node_name = observation.node_name;
    link.peer_node_name = peer.peer_node_name;
    link.peer_endpoint = peer.peer_endpoint;
    link.local_interface = peer.local_interface;
    link.remote_address = peer.remote_address;
    link.seen_udp = peer.seen_udp;
    link.tcp_reachable = peer.tcp_reachable;
    link.rtt_ms = peer.rtt_ms;
    link.last_seen_at = peer.last_seen_at.empty() ? observation.heartbeat_at : peer.last_seen_at;
    link.last_probe_at = peer.last_probe_at.empty() ? observation.heartbeat_at : peer.last_probe_at;
    store->UpsertHostPeerLink(link);
  }
}

json BuildPeerLinksPayload(
    const HostdHttpSupport& support,
    const std::vector<naim::HostPeerLinkRecord>& links) {
  std::map<std::pair<std::string, std::string>, naim::HostPeerLinkRecord> by_direction;
  for (const auto& link : links) {
    by_direction[{link.observer_node_name, link.peer_node_name}] = link;
  }
  json items = json::array();
  int direct_count = 0;
  int partial_count = 0;
  int stale_count = 0;
  for (const auto& link : links) {
    const auto reverse_it =
        by_direction.find({link.peer_node_name, link.observer_node_name});
    const std::optional<naim::HostPeerLinkRecord> reverse =
        reverse_it == by_direction.end()
            ? std::nullopt
            : std::optional<naim::HostPeerLinkRecord>(reverse_it->second);
    json item = BuildPeerLinkPayload(support, link, reverse);
    const std::string state = item.value("state", std::string{});
    if (state == "direct") {
      ++direct_count;
    } else if (state == "partial") {
      ++partial_count;
    } else {
      ++stale_count;
    }
    items.push_back(std::move(item));
  }
  return json{
      {"items", std::move(items)},
      {"summary",
       json{{"total", links.size()},
            {"direct", direct_count},
            {"partial", partial_count},
            {"stale", stale_count}}},
  };
}

std::string BuildHostRequestAad(
    const std::string& message_type,
    const std::string& node_name,
    std::int64_t sequence_number) {
  return "request\n" + message_type + "\n" + node_name + "\n" +
         std::to_string(sequence_number);
}

std::string BuildHostResponseAad(
    const std::string& message_type,
    const std::string& node_name,
    std::int64_t sequence_number) {
  return "response\n" + message_type + "\n" + node_name + "\n" +
         std::to_string(sequence_number);
}

json BuildAssignmentPayloadItem(const naim::HostAssignment& assignment) {
  json progress = nullptr;
  if (!assignment.progress_json.empty() && assignment.progress_json != "{}") {
    progress = json::parse(assignment.progress_json);
  }
  return json{
      {"id", assignment.id},
      {"node_name", assignment.node_name},
      {"plane_name", assignment.plane_name},
      {"desired_generation", assignment.desired_generation},
      {"attempt_count", assignment.attempt_count},
      {"max_attempts", assignment.max_attempts},
      {"assignment_type", assignment.assignment_type},
      {"desired_state_json", assignment.desired_state_json},
      {"artifacts_root", assignment.artifacts_root},
      {"status", naim::ToString(assignment.status)},
      {"status_message", assignment.status_message},
      {"progress", progress},
  };
}

naim::HostObservation ParseHostObservationPayload(const json& payload) {
  naim::HostObservation observation;
  observation.node_name = payload.value("node_name", std::string{});
  observation.plane_name = payload.value("plane_name", std::string{});
  if (payload.contains("applied_generation") &&
      !payload.at("applied_generation").is_null()) {
    observation.applied_generation = payload.at("applied_generation").get<int>();
  }
  if (payload.contains("last_assignment_id") &&
      !payload.at("last_assignment_id").is_null()) {
    observation.last_assignment_id = payload.at("last_assignment_id").get<int>();
  }
  observation.status = naim::ParseHostObservationStatus(
      payload.value("status", std::string("idle")));
  observation.status_message = payload.value("status_message", std::string{});
  observation.observed_state_json =
      payload.value("observed_state_json", std::string{});
  observation.runtime_status_json =
      payload.value("runtime_status_json", std::string{});
  observation.instance_runtime_json =
      payload.value("instance_runtime_json", std::string{});
  observation.gpu_telemetry_json =
      payload.value("gpu_telemetry_json", std::string{});
  observation.disk_telemetry_json =
      payload.value("disk_telemetry_json", std::string{});
  observation.network_telemetry_json =
      payload.value("network_telemetry_json", std::string{});
  observation.cpu_telemetry_json =
      payload.value("cpu_telemetry_json", std::string{});
  observation.heartbeat_at = payload.value("heartbeat_at", std::string{});
  return observation;
}

json ParseCapabilitiesJson(const std::string& capabilities_json) {
  if (capabilities_json.empty()) {
    return json::object();
  }
  const json parsed = json::parse(capabilities_json, nullptr, false);
  return parsed.is_discarded() ? json::object() : parsed;
}

// The link address of a host (see naim::PlaneLinkSpec) must be one IP
// address that is not a loopback or unspecified address.
bool IsUsableLinkAddress(const std::string& value) {
  in_addr ipv4{};
  in6_addr ipv6{};
  if (inet_pton(AF_INET, value.c_str(), &ipv4) == 1) {
    return !value.starts_with("127.") && value != "0.0.0.0";
  }
  return inet_pton(AF_INET6, value.c_str(), &ipv6) == 1 && value != "::1" &&
         value != "::";
}

bool IsUsableAbsoluteHostPath(const std::string& value) {
  return !value.empty() && value.front() == '/' &&
         value.rfind("/naim/", 0) != 0;
}

std::string NormalizePathString(const std::filesystem::path& path) {
  return path.lexically_normal().string();
}

bool PathBelongsToRoot(
    const std::filesystem::path& path,
    const std::filesystem::path& root) {
  const auto normalized_path = path.lexically_normal();
  const auto normalized_root = root.lexically_normal();
  const auto relative = normalized_path.lexically_relative(normalized_root);
  if (relative.empty()) {
    return true;
  }
  const auto relative_text = relative.string();
  return relative_text != ".." && relative_text.rfind("../", 0) != 0 &&
         relative_text.rfind("..\\", 0) != 0;
}

// The LAN endpoint of the source when both hosts see a direct peer link.
std::optional<std::string> DirectPeerEndpoint(
    const HostdHttpSupport& support,
    naim::ControllerStore& store,
    const std::string& requester_node_name,
    const std::string& source_node_name) {
  const auto forward_links = store.LoadHostPeerLinks(requester_node_name, source_node_name);
  const auto reverse_links = store.LoadHostPeerLinks(source_node_name, requester_node_name);
  if (forward_links.empty()) return std::nullopt;
  const std::optional<naim::HostPeerLinkRecord> reverse =
      reverse_links.empty() ? std::nullopt
                            : std::optional<naim::HostPeerLinkRecord>(reverse_links.front());
  if (PeerLinkState(support, forward_links.front(), reverse) != "direct") return std::nullopt;
  return forward_links.front().peer_endpoint;
}

bool HostAllowsModelArtifactSource(
    const HostdHttpSupport& support,
    const naim::RegisteredHostRecord& host) {
  return host.registration_state == "registered" &&
         host.session_state == "connected" &&
         SqlTimestampIsFuture(support, host.session_expires_at) &&
         (host.storage_role_enabled || host.derived_role == "storage" ||
          host.derived_role == "worker");
}

std::string HostStorageRoot(const naim::RegisteredHostRecord& host) {
  const json capabilities = ParseCapabilitiesJson(host.capabilities_json);
  if (capabilities.contains("storage_root") && capabilities["storage_root"].is_string()) {
    return capabilities["storage_root"].get<std::string>();
  }
  return {};
}

bool HostCanServeModelArtifactPath(
    const HostdHttpSupport& support,
    const naim::RegisteredHostRecord& host,
    const std::string& source_path) {
  if (!HostAllowsModelArtifactSource(support, host) ||
      !IsUsableAbsoluteHostPath(source_path)) {
    return false;
  }
  const std::string storage_root = HostStorageRoot(host);
  return IsUsableAbsoluteHostPath(storage_root) &&
         PathBelongsToRoot(source_path, storage_root);
}

std::optional<std::string> ResolveModelArtifactSourceNode(
    const HostdHttpSupport& support,
    naim::ControllerStore& store,
    const std::string& requested_source_node_name,
    const std::string& source_path) {
  if (!IsUsableAbsoluteHostPath(source_path)) {
    return std::nullopt;
  }
  const std::string normalized_source =
      NormalizePathString(std::filesystem::path(source_path));
  if (!requested_source_node_name.empty()) {
    const auto host = store.LoadRegisteredHost(requested_source_node_name);
    if (host.has_value() &&
        HostCanServeModelArtifactPath(support, *host, normalized_source)) {
      return host->node_name;
    }
    return std::nullopt;
  }

  for (const auto& job : store.LoadModelLibraryDownloadJobs("completed")) {
    if (job.node_name.empty()) {
      continue;
    }
    std::vector<std::string> paths = job.retained_output_paths;
    paths.insert(paths.end(), job.target_paths.begin(), job.target_paths.end());
    for (const auto& path : paths) {
      if (NormalizePathString(std::filesystem::path(path)) == normalized_source) {
        const auto host = store.LoadRegisteredHost(job.node_name);
        if (host.has_value() &&
            HostCanServeModelArtifactPath(support, *host, normalized_source)) {
          return host->node_name;
        }
      }
    }
  }

  for (const auto& host : store.LoadRegisteredHosts()) {
    if (HostCanServeModelArtifactPath(support, host, normalized_source)) {
      return host.node_name;
    }
  }
  return std::nullopt;
}

std::vector<std::string> ParseRequestedSourcePaths(const json& body) {
  std::vector<std::string> source_paths;
  if (body.contains("source_paths") && body.at("source_paths").is_array()) {
    for (const auto& item : body.at("source_paths")) {
      if (!item.is_string()) {
        continue;
      }
      const std::string path = NormalizePathString(std::filesystem::path(item.get<std::string>()));
      if (!path.empty()) {
        source_paths.push_back(path);
      }
    }
  }
  if (source_paths.empty()) {
    const std::string source_path =
        NormalizePathString(std::filesystem::path(body.value("source_path", std::string{})));
    if (!source_path.empty()) {
      source_paths.push_back(source_path);
    }
  }
  std::sort(source_paths.begin(), source_paths.end());
  source_paths.erase(std::unique(source_paths.begin(), source_paths.end()), source_paths.end());
  return source_paths;
}

HostInventorySummary BuildInventorySummary(
    const naim::RegisteredHostRecord& host,
    const naim::HostObservation& observation) {
  HostInventorySummary summary;
  const json capabilities = ParseCapabilitiesJson(host.capabilities_json);
  if (capabilities.contains("storage_root") && capabilities["storage_root"].is_string()) {
    summary.storage_root = capabilities["storage_root"].get<std::string>();
  }
  if (!observation.gpu_telemetry_json.empty()) {
    summary.gpu_count = static_cast<int>(
        naim::DeserializeGpuTelemetryJson(observation.gpu_telemetry_json).devices.size());
  }
  if (!observation.cpu_telemetry_json.empty()) {
    summary.total_memory_bytes =
        naim::DeserializeCpuTelemetryJson(observation.cpu_telemetry_json).total_memory_bytes;
  }
  if (!observation.disk_telemetry_json.empty()) {
    const auto disks = naim::DeserializeDiskTelemetryJson(observation.disk_telemetry_json);
    // The authenticated current inventory overrides the initial registration
    // path.
    for (const auto& item : disks.items) {
      if (item.disk_name == "storage-root" && !item.mount_point.empty()) {
        summary.storage_root = item.mount_point;
        break;
      }
    }
    for (const auto& item : disks.items) {
      if (item.disk_name == "storage-root" ||
          (!summary.storage_root.empty() && item.mount_point == summary.storage_root)) {
        summary.storage_total_bytes = item.total_bytes;
        summary.storage_free_bytes = item.free_bytes;
        summary.has_storage_capacity = item.total_bytes > 0;
        if (summary.storage_root.empty()) {
          summary.storage_root = item.mount_point;
        }
        break;
      }
    }
  }
  return summary;
}

constexpr std::uint64_t kStorageRoleMinDiskBytes =
    100ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t kWorkerMinRamBytes =
    32ULL * 1024ULL * 1024ULL * 1024ULL;

std::pair<std::string, std::string> DeriveRole(const HostInventorySummary& summary) {
  if (summary.gpu_count == 0 &&
      summary.storage_total_bytes > kStorageRoleMinDiskBytes) {
    return {"storage", "eligible: no gpu, disk > 100 GB"};
  }
  if (summary.gpu_count >= 1 &&
      summary.total_memory_bytes >= kWorkerMinRamBytes &&
      summary.storage_total_bytes > kStorageRoleMinDiskBytes) {
    return {"worker", "eligible: gpu >= 1, ram >= 32 GB, disk > 100 GB"};
  }
  if (summary.storage_total_bytes <= kStorageRoleMinDiskBytes) {
    return {"ineligible", "disk <= 100 GB"};
  }
  if (summary.gpu_count >= 1 && summary.total_memory_bytes < kWorkerMinRamBytes) {
    return {"ineligible", "gpu present but ram < 32 GB"};
  }
  return {"ineligible", "inventory does not match storage or worker role"};
}

json MergeCapabilities(
    const std::string& capabilities_json,
    const HostInventorySummary& summary) {
  json capabilities = ParseCapabilitiesJson(capabilities_json);
  if (!summary.storage_root.empty()) {
    capabilities["storage_root"] = summary.storage_root;
  }
  if (summary.total_memory_bytes > 0) {
    capabilities["total_memory_bytes"] = summary.total_memory_bytes;
  }
  capabilities["gpu_count"] = summary.gpu_count;
  if (summary.has_storage_capacity) {
    capabilities["storage_total_bytes"] = summary.storage_total_bytes;
    capabilities["storage_free_bytes"] = summary.storage_free_bytes;
  }
  return capabilities;
}

json BuildDiskRuntimeStatePayloadItem(const naim::DiskRuntimeState& state) {
  return json{
      {"disk_name", state.disk_name},
      {"plane_name", state.plane_name},
      {"node_name", state.node_name},
      {"image_path", state.image_path},
      {"filesystem_type", state.filesystem_type},
      {"loop_device", state.loop_device},
      {"mount_point", state.mount_point},
      {"runtime_state", state.runtime_state},
      {"attached_at", state.attached_at},
      {"mounted_at", state.mounted_at},
      {"last_verified_at", state.last_verified_at},
      {"status_message", state.status_message},
      {"updated_at", state.updated_at},
  };
}

naim::DiskRuntimeState ParseDiskRuntimeStatePayload(const json& payload) {
  naim::DiskRuntimeState state;
  state.disk_name = payload.value("disk_name", std::string{});
  state.plane_name = payload.value("plane_name", std::string{});
  state.node_name = payload.value("node_name", std::string{});
  state.image_path = payload.value("image_path", std::string{});
  state.filesystem_type = payload.value("filesystem_type", std::string{});
  state.loop_device = payload.value("loop_device", std::string{});
  state.mount_point = payload.value("mount_point", std::string{});
  state.runtime_state = payload.value("runtime_state", std::string{});
  state.attached_at = payload.value("attached_at", std::string{});
  state.mounted_at = payload.value("mounted_at", std::string{});
  state.last_verified_at = payload.value("last_verified_at", std::string{});
  state.status_message = payload.value("status_message", std::string{});
  return state;
}

std::map<std::string, naim::HostAssignment> BuildLatestPlaneAssignmentsByNode(
    const std::vector<naim::HostAssignment>& assignments) {
  std::map<std::string, naim::HostAssignment> latest;
  for (const auto& assignment : assignments) {
    auto it = latest.find(assignment.node_name);
    if (it == latest.end() || it->second.id < assignment.id) {
      latest[assignment.node_name] = assignment;
    }
  }
  return latest;
}

}  // namespace

HostdHttpService::HostdHttpService(HostdHttpSupport support)
    : support_(std::move(support)) {}

std::optional<HttpResponse> HostdHttpService::HandleRequest(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (!StartsWithPathPrefix(request.path, "/api/v1/hostd/")) {
    return std::nullopt;
  }
  if (request.path == "/api/v1/hostd/register") {
    return HandleRegister(db_path, request);
  }
  if (request.path == "/api/v1/hostd/hosts") {
    return HandleHosts(db_path, request);
  }
  if (request.path == "/api/v1/hostd/peer-links") {
    return HandlePeerLinks(db_path, request);
  }
  if (request.path == "/api/v1/hostd/file-transfer-tickets") {
    return HandleFileTransferTickets(db_path, request);
  }
  if (request.path == "/api/v1/hostd/file-transfer-tickets/validate") {
    return HandleFileTransferTicketValidate(db_path, request);
  }
  if (request.path == "/api/v1/hostd/image-transfer-tickets") {
    return HandleImageTransferTickets(db_path, request);
  }
  if (request.path == "/api/v1/hostd/controller-checks/exchange")
    return HandleControllerCheckExchange(db_path, request);
  if (request.path == "/api/v1/hostd/training-budget/exchange") {
    return HandleTrainingBudgetExchange(db_path, request);
  }
  if (request.path == "/api/v1/hostd/training-uploads/exchange") {
    return HandleTrainingUploadExchange(db_path, request);
  }
  if (request.path == "/api/v1/hostd/file-upload-tickets") {
    return HandleFileUploadTickets(db_path, request);
  }
  if (request.path == "/api/v1/hostd/file-upload-tickets/validate") {
    return HandleFileUploadTicketValidate(db_path, request);
  }
  if (StartsWithPathPrefix(request.path, "/api/v1/hostd/hosts/")) {
    return HandleHostPath(db_path, request);
  }
  if (request.path == "/api/v1/hostd/session/open") {
    return HandleSessionOpen(db_path, request);
  }
  if (request.path == "/api/v1/hostd/session/heartbeat") {
    return HandleSessionHeartbeat(db_path, request);
  }
  if (request.path == "/api/v1/hostd/assignments/next") {
    return HandleNextAssignment(db_path, request);
  }
  if (StartsWithPathPrefix(request.path, "/api/v1/hostd/assignments/")) {
    return HandleAssignmentAction(db_path, request);
  }
  if (request.path == "/api/v1/hostd/model-artifacts/chunks/request") {
    return HandleModelArtifactChunkRequest(db_path, request);
  }
  if (request.path == "/api/v1/hostd/model-artifacts/chunks/poll") {
    return HandleModelArtifactChunkPoll(db_path, request);
  }
  if (request.path == "/api/v1/hostd/model-artifacts/manifest/request") {
    return HandleModelArtifactManifestRequest(db_path, request);
  }
  if (request.path == "/api/v1/hostd/model-artifacts/manifest/poll") {
    return HandleModelArtifactManifestPoll(db_path, request);
  }
  if (request.path == "/api/v1/hostd/observations") {
    return HandleObservations(db_path, request);
  }
  if (request.path == "/api/v1/hostd/telemetry") {
    return HandleTelemetry(db_path, request);
  }
  if (request.path == "/api/v1/hostd/events") {
    return HandleEvents(db_path, request);
  }
  if (request.path == "/api/v1/hostd/disk-runtime-state") {
    return HandleDiskRuntimeState(db_path, request);
  }
  if (request.path == "/api/v1/hostd/disk-runtime-state/load") {
    return HandleDiskRuntimeStateLoad(db_path, request);
  }
  return support_.build_json_response(404, json{{"status", "not_found"}}, {});
}

namespace {

class HostdRequestContext {
 public:
   HostdRequestContext(const HostdHttpSupport &support,
                       const std::string &db_path)
       : support_(support), db_path_(db_path), store_(db_path),
         sessions_(db_path) {
     store_.Initialize();
   }

  naim::ControllerStore& store() { return store_; }

  HttpResponse Json(
      int status_code,
      const json& payload,
      const std::map<std::string, std::string>& headers = {}) const {
    return support_.build_json_response(status_code, payload, headers);
  }

  std::optional<naim::RegisteredHostRecord> Authenticate(
      const HttpRequest& request,
      const std::optional<std::string>& expected_node_name = std::nullopt) {
    const auto token_it = request.headers.find("x-naim-host-session");
    if (token_it == request.headers.end() || token_it->second.empty()) {
      return std::nullopt;
    }
    const auto node_name_it = request.headers.find("x-naim-host-node");
    if (node_name_it == request.headers.end() || node_name_it->second.empty()) {
      return std::nullopt;
    }
    const auto host = store_.LoadRegisteredHost(node_name_it->second);
    if (!host.has_value()) {
      return std::nullopt;
    }
    if (expected_node_name.has_value() && *expected_node_name != host->node_name) {
      return std::nullopt;
    }
    if (host->registration_state != "registered") {
      return std::nullopt;
    }
    session_ = sessions_.Authenticate(host->node_name, token_it->second,
                                      support_.utc_now_sql_timestamp());
    if (!session_ || session_->epoch != host->session_token ||
        session_->key_fingerprint !=
            naim::ComputeKeyFingerprintHex(host->public_key_base64))
      return std::nullopt;
    return host;
  }

  void UpdateHeartbeat(const naim::RegisteredHostRecord &host) {
    if (!session_)
      throw std::runtime_error("invalid or missing host session");
    sessions_.UpdateHeartbeat(*session_, host.session_state,
                              host.status_message,
                              support_.utc_now_sql_timestamp(),
                              support_.sql_timestamp_after_seconds(600));
  }

  void UpdateInventory(const naim::RegisteredHostRecord &host) {
    if (!session_)
      throw std::runtime_error("invalid or missing host session");
    sessions_.UpdateInventory(*session_, host.derived_role, host.role_reason,
                              host.last_inventory_scan_at,
                              host.capabilities_json);
  }

  json ParseEncryptedBody(
      const HttpRequest& request,
      naim::RegisteredHostRecord* host,
      const std::string& message_type) {
    const json body = ParseJsonBody(request);
    if (!body.value("encrypted", false)) {
      return body;
    }
    const std::int64_t sequence_number =
        body.value("sequence_number", static_cast<std::int64_t>(0));
    if (!session_ || sequence_number <= session_->request_sequence) {
      throw std::runtime_error("stale or replayed host session request");
    }
    const naim::EncryptedEnvelope envelope{
        body.value("nonce", std::string{}),
        body.value("ciphertext", std::string{}),
    };
    const std::string decrypted = naim::DecryptEnvelopeBase64(
        envelope, session_->token,
        BuildHostRequestAad(message_type, host->node_name, sequence_number));
    sessions_.ConsumeRequest(*session_, sequence_number,
                             support_.utc_now_sql_timestamp(),
                             support_.sql_timestamp_after_seconds(600));
    session_->request_sequence = sequence_number;
    if (decrypted.empty()) {
      return json::object();
    }
    return json::parse(decrypted);
  }

  HttpResponse EncryptedResponse(
      naim::RegisteredHostRecord* host,
      const std::string& message_type,
      const json& payload) {
    if (!session_)
      throw std::runtime_error("invalid or missing host session");
    const std::string response_session_token = session_->token;
    const std::string response_node_name = host->node_name;
    const auto response_sequence =
        sessions_.NextResponse(*session_, support_.utc_now_sql_timestamp());
    const naim::EncryptedEnvelope envelope = naim::EncryptEnvelopeBase64(
        payload.dump(), response_session_token,
        BuildHostResponseAad(message_type, response_node_name,
                             response_sequence));
    return Json(200, json{
                         {"encrypted", true},
                         {"sequence_number", response_sequence},
                         {"nonce", envelope.nonce_base64},
                         {"ciphertext", envelope.ciphertext_base64},
                     });
  }

  naim::controller::HostRegistryService MakeHostRegistryService() const {
    return naim::controller::HostRegistryService(
        db_path_, support_.host_registry_event_sink());
  }

  void EmitHostRegistryEvent(
      const std::string& event_type,
      const std::string& message,
      const json& payload,
      const std::string& node_name,
      const std::string& severity) {
    support_.host_registry_event_sink()(
        store_, event_type, message, payload, node_name, severity);
  }

  const HostdHttpSupport& support() const { return support_; }

 private:
  const HostdHttpSupport& support_;
  std::string db_path_;
  naim::ControllerStore store_;
  naim::controller::HostdSessionStore sessions_;
  std::optional<naim::controller::HostdSession> session_;
};

}  // namespace

HttpResponse HostdHttpService::HandleRegister(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = ParseJsonBody(request);
    const std::string node_name = body.value("node_name", std::string{});
    if (node_name.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required field 'node_name'"}},
          {});
    }
    HostdRequestContext context(support_, db_path);
    auto current = context.store().LoadRegisteredHost(node_name);
    if (!current.has_value()) {
      return context.Json(
          404,
          json{{"status", "not_found"},
               {"message", "host node is not provisioned"}});
    }
    naim::RegisteredHostRecord host = *current;
    const std::string onboarding_key = body.value("onboarding_key", std::string{});
    if (host.onboarding_key_hash.empty()) {
      return context.Json(
          409,
          json{{"status", "conflict"},
               {"message", "host node does not accept onboarding registration"}});
    }
    if (onboarding_key.empty() ||
        naim::ComputeSha256Hex(onboarding_key) != host.onboarding_key_hash) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid onboarding key"}});
    }
    host.node_name = node_name;
    host.advertised_address =
        body.value("advertised_address", host.advertised_address);
    host.public_key_base64 =
        body.value("public_key_base64", host.public_key_base64);
    host.controller_public_key_fingerprint = body.value(
        "controller_public_key_fingerprint",
        host.controller_public_key_fingerprint);
    host.transport_mode = body.value(
        "transport_mode",
        host.transport_mode.empty() ? "out" : host.transport_mode);
    host.execution_mode = body.value(
        "execution_mode",
        host.execution_mode.empty() ? std::string("mixed") : host.execution_mode);
    naim::ParseHostExecutionMode(host.execution_mode);
    host.registration_state = body.value(
        "registration_state",
        std::string("registered"));
    host.onboarding_key_hash.clear();
    host.onboarding_state = "completed";
    host.session_state = body.value(
        "session_state",
        host.session_state.empty() ? "disconnected" : host.session_state);
    host.session_token.clear();
    host.session_expires_at.clear();
    host.capabilities_json = body.value("capabilities_json", std::string("{}"));
    host.status_message = body.value(
        "status_message", std::string("registered via host-agent API"));
    context.store().UpsertRegisteredHost(host);
    context.EmitHostRegistryEvent(
        "registered",
        "registered host node",
        json{{"transport_mode", host.transport_mode},
             {"execution_mode", host.execution_mode}},
        node_name,
        "info");
    return context.Json(
        200,
        json{{"service", "naim-controller"},
             {"node_name", node_name},
             {"registration_state", host.registration_state},
             {"controller_public_key_fingerprint",
              host.controller_public_key_fingerprint.empty()
                  ? json(nullptr)
                  : json(host.controller_public_key_fingerprint)}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleHosts(
    const std::string& db_path,
    const HttpRequest& request) const {
  try {
    HostdRequestContext context(support_, db_path);
    if (request.method == "POST") {
      const json body = ParseJsonBody(request);
      const std::string node_name = body.value("node_name", std::string{});
      if (node_name.empty()) {
        return context.Json(
            400,
            json{{"status", "bad_request"},
                 {"message", "missing required field 'node_name'"}});
      }
      try {
        return context.Json(
            200, context.MakeHostRegistryService().ProvisionHostPayload(node_name));
      } catch (const std::invalid_argument& error) {
        return context.Json(
            409, json{{"status", "conflict"}, {"message", error.what()}});
      }
    }
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    return context.Json(
        200,
        context.MakeHostRegistryService().BuildPayload(
            FindQueryStringValue(request, "node")));
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandlePeerLinks(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "GET") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto node_name = FindQueryStringValue(request, "node");
    context.store().DeleteStaleHostPeerLinks(
        support_.sql_timestamp_after_seconds(-kPeerLinkFreshSeconds));
    const auto links = context.store().LoadHostPeerLinks(node_name, std::nullopt);
    json payload = BuildPeerLinksPayload(support_, links);
    payload["service"] = "naim-controller";
    payload["node_name"] = node_name.has_value() ? json(*node_name) : json(nullptr);
    return context.Json(200, payload);
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleFileTransferTickets(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "file-transfer-tickets/create");
    const std::string requester_node_name =
        body.value("requester_node_name", host.node_name);
    const std::string source_node_name =
        body.value("source_node_name", std::string{});
    if (requester_node_name != host.node_name || source_node_name.empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "invalid requester_node_name or source_node_name"}});
    }
    std::vector<std::string> source_paths;
    const auto requested = body.value("source_paths", json::array());
    const auto source = context.store().LoadRegisteredHost(source_node_name);
    if (!source || !HostAllowsModelArtifactSource(support_, *source) ||
        !requested.is_array() || requested.empty() || requested.size() > 256) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message",
                "Select bounded file paths on a connected storage node."}});
    }
    std::size_t path_bytes = 0;
    for (const auto &value : requested) {
      if (!value.is_string())
        return context.Json(400,
                            json{{"status", "bad_request"},
                                 {"message", "File paths must be strings."}});
      const auto text = value.get<std::string>();
      std::filesystem::path path(text);
      if (text.empty() || text.find('\0') != std::string::npos ||
          text.find('\\') != std::string::npos ||
          path.lexically_normal().generic_string() != text ||
          std::any_of(path.begin(), path.end(), [](const auto &part) {
            return part == "." || part == "..";
          }))
        return context.Json(
            400,
            json{{"status", "bad_request"},
                 {"message", "Use normalized file paths inside storage."}});
      if (!path.is_absolute())
        path = std::filesystem::path(HostStorageRoot(*source)) / path;
      const auto resolved = path.generic_string();
      if (!HostCanServeModelArtifactPath(support_, *source, resolved) ||
          resolved.size() > 64U * 1024U - path_bytes)
        return context.Json(
            400, json{{"status", "bad_request"},
                      {"message",
                       "File paths must stay inside bounded storage paths."}});
      path_bytes += resolved.size();
      source_paths.push_back(resolved);
    }
    if (source_paths.empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "source_paths must not be empty"}});
    }
    const auto source_endpoint = DirectPeerEndpoint(
        support_, context.store(), requester_node_name, source_node_name);
    if (!source_endpoint.has_value()) {
      return context.EncryptedResponse(
          &host,
          "file-transfer-tickets/create",
          json{{"service", "naim-controller"},
               {"status", "not_available"},
               {"message", "source node is not directly reachable over LAN"}});
    }
    naim::FileTransferTicketRecord ticket;
    ticket.ticket_id = naim::RandomTokenBase64(32);
    ticket.source_node_name = source_node_name;
    ticket.requester_node_name = requester_node_name;
    ticket.source_paths_json = json(source_paths).dump();
    ticket.expires_at = support_.sql_timestamp_after_seconds(kTransferTicketTtlSeconds);
    ticket.max_chunk_bytes = kMaxPeerTransferChunkBytes;
    context.store().InsertFileTransferTicket(ticket);
    return context.EncryptedResponse(
        &host, "file-transfer-tickets/create",
        json{{"service", "naim-controller"},
             {"status", "issued"},
             {"reuse_manifests",
              body.value("batch", false)
                  ? naim::controller::TrainingStorageReuseHints(
                        context.store(), db_path, host.node_name)
                  : json::array()},
             {"ticket_id", ticket.ticket_id},
             {"source_node_name", ticket.source_node_name},
             {"requester_node_name", ticket.requester_node_name},
             {"source_paths", source_paths},
             {"source_endpoint", *source_endpoint},
             {"expires_at", ticket.expires_at},
             {"max_chunk_bytes", ticket.max_chunk_bytes}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleImageTransferTickets(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "image-transfer-tickets/create");
    const std::string source_node_name = body.value("source_node_name", std::string{});
    const std::string image = body.value("image", std::string{});
    const auto source = source_node_name.empty() || source_node_name == host.node_name
                            ? std::nullopt
                            : context.store().LoadRegisteredHost(source_node_name);
    if (!source.has_value() || source->registration_state != "registered" ||
        source->session_state != "connected" || !naim::PeerImagePolicy::IsTransferable(image)) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message",
                "Select a NAIM release image on another connected host."}});
    }
    const auto source_endpoint = DirectPeerEndpoint(
        support_, context.store(), host.node_name, source_node_name);
    if (!source_endpoint.has_value()) {
      return context.EncryptedResponse(
          &host,
          "image-transfer-tickets/create",
          json{{"service", "naim-controller"},
               {"status", "not_available"},
               {"message", "source node is not directly reachable over LAN"}});
    }
    naim::FileTransferTicketRecord ticket;
    ticket.ticket_id = naim::RandomTokenBase64(32);
    ticket.source_node_name = source_node_name;
    ticket.requester_node_name = host.node_name;
    ticket.source_paths_json = json::array({naim::PeerImagePolicy::TicketEntry(image)}).dump();
    ticket.expires_at = support_.sql_timestamp_after_seconds(kImageTransferTicketTtlSeconds);
    context.store().InsertFileTransferTicket(ticket);
    return context.EncryptedResponse(
        &host, "image-transfer-tickets/create",
        json{{"service", "naim-controller"},
             {"status", "issued"},
             {"ticket_id", ticket.ticket_id},
             {"source_node_name", ticket.source_node_name},
             {"requester_node_name", ticket.requester_node_name},
             {"image", image},
             {"source_endpoint", *source_endpoint},
             {"expires_at", ticket.expires_at}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleFileTransferTicketValidate(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "file-transfer-tickets/validate");
    const std::string ticket_id = body.value("ticket_id", std::string{});
    const auto ticket = context.store().LoadFileTransferTicket(ticket_id);
    if (!ticket.has_value() || ticket->source_node_name != host.node_name) {
      return context.EncryptedResponse(
          &host,
          "file-transfer-tickets/validate",
          json{{"service", "naim-controller"},
               {"status", "denied"},
               {"message", "ticket not found for this source node"}});
    }
    const auto expiry_age = support_.timestamp_age_seconds(ticket->expires_at);
    if (!expiry_age.has_value() || *expiry_age >= 0) {
      return context.EncryptedResponse(
          &host,
          "file-transfer-tickets/validate",
          json{{"service", "naim-controller"},
               {"status", "expired"},
               {"message", "ticket expired"}});
    }
    context.store().MarkFileTransferTicketValidated(
        ticket->ticket_id,
        support_.utc_now_sql_timestamp());
    json source_paths = json::parse(ticket->source_paths_json, nullptr, false);
    if (!source_paths.is_array()) {
      source_paths = json::array();
    }
    return context.EncryptedResponse(
        &host,
        "file-transfer-tickets/validate",
        json{{"service", "naim-controller"},
             {"status", "valid"},
             {"ticket_id", ticket->ticket_id},
             {"source_node_name", ticket->source_node_name},
             {"requester_node_name", ticket->requester_node_name},
             {"requester_controller_fingerprint", ticket->requester_controller_fingerprint},
             {"requester_kind", ticket->requester_controller_fingerprint.empty() ? "worker" : "controller"},
             {"source_paths", source_paths},
             {"expires_at", ticket->expires_at},
             {"max_chunk_bytes", ticket->max_chunk_bytes}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleFileUploadTickets(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "file-upload-tickets/create");
    const std::string uploader_node_name =
        body.value("uploader_node_name", host.node_name);
    const std::string target_node_name =
        body.value("target_node_name", std::string{});
    const std::string target_relative_path =
        std::filesystem::path(body.value("target_relative_path", std::string{}))
            .lexically_normal()
            .generic_string();
    const std::string sha256 = body.value("sha256", std::string{});
    const auto declared_size = body.value("size_bytes", json(nullptr));
    const bool valid_size =
        declared_size.is_number_integer() && declared_size >= 0 &&
        declared_size <= std::numeric_limits<std::int64_t>::max();
    const std::uintmax_t size_bytes =
        valid_size ? declared_size.get<std::uintmax_t>() : 0;
    const bool if_missing = body.value("if_missing", true);
    const auto purpose = body.value("purpose", std::string("file"));
    if (uploader_node_name != host.node_name || target_node_name.empty() ||
        !IsSafeRelativePath(target_relative_path) || !valid_size ||
        (purpose != "file" && purpose != "batch-v1") ||
        (purpose == "batch-v1" &&
         (target_relative_path != "training/artifacts" ||
          size_bytes > 8 * 1024 * 1024)) ||
        sha256.size() != 64 ||
        !std::all_of(sha256.begin(), sha256.end(),
                     [](unsigned char c) { return std::isxdigit(c); })) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "invalid uploader, target, path, sha256, or size"}});
    }
    const auto target_endpoint = DirectPeerEndpoint(
        support_, context.store(), uploader_node_name, target_node_name);
    if (!target_endpoint.has_value()) {
      return context.EncryptedResponse(
          &host,
          "file-upload-tickets/create",
          json{{"service", "naim-controller"},
               {"status", "not_available"},
               {"message", "target node is not directly reachable over LAN"}});
    }
    naim::FileUploadTicketRecord ticket;
    ticket.purpose = purpose;
    ticket.ticket_id = naim::RandomTokenBase64(32);
    ticket.target_node_name = target_node_name;
    ticket.uploader_node_name = uploader_node_name;
    ticket.target_relative_path = target_relative_path;
    ticket.sha256 = sha256;
    ticket.size_bytes = size_bytes;
    ticket.if_missing = if_missing;
    ticket.expires_at = support_.sql_timestamp_after_seconds(kTransferTicketTtlSeconds);
    ticket.max_chunk_bytes = kMaxPeerTransferChunkBytes;
    context.store().InsertFileUploadTicket(ticket);
    return context.EncryptedResponse(
        &host, "file-upload-tickets/create",
        json{{"service", "naim-controller"},
             {"status", "issued"},
             {"ticket_id", ticket.ticket_id},
             {"target_node_name", ticket.target_node_name},
             {"uploader_node_name", ticket.uploader_node_name},
             {"target_relative_path", ticket.target_relative_path},
             {"target_endpoint", *target_endpoint},
             {"sha256", ticket.sha256},
             {"purpose", ticket.purpose},
             {"size_bytes", ticket.size_bytes},
             {"if_missing", ticket.if_missing},
             {"expires_at", ticket.expires_at},
             {"max_chunk_bytes", ticket.max_chunk_bytes}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleFileUploadTicketValidate(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "file-upload-tickets/validate");
    const std::string ticket_id = body.value("ticket_id", std::string{});
    const auto ticket = context.store().LoadFileUploadTicket(ticket_id);
    if (!ticket.has_value() || ticket->target_node_name != host.node_name) {
      return context.EncryptedResponse(
          &host,
          "file-upload-tickets/validate",
          json{{"service", "naim-controller"},
               {"status", "denied"},
               {"message", "ticket not found for this target node"}});
    }
    const auto expiry_age = support_.timestamp_age_seconds(ticket->expires_at);
    if (!expiry_age.has_value() || *expiry_age >= 0) {
      return context.EncryptedResponse(
          &host,
          "file-upload-tickets/validate",
          json{{"service", "naim-controller"},
               {"status", "expired"},
               {"message", "ticket expired"}});
    }
    context.store().MarkFileUploadTicketValidated(
        ticket->ticket_id,
        support_.utc_now_sql_timestamp());
    const auto reuse = ticket->purpose == "batch-v1"
                           ? naim::controller::TrainingStorageReuseHints(
                                 context.store(), db_path, host.node_name)
                           : json::array();
    return context.EncryptedResponse(
        &host, "file-upload-tickets/validate",
        json{{"service", "naim-controller"},
             {"status", "valid"},
             {"reuse_manifests", reuse},
             {"ticket_id", ticket->ticket_id},
             {"target_node_name", ticket->target_node_name},
             {"uploader_node_name", ticket->uploader_node_name},
             {"target_relative_path", ticket->target_relative_path},
             {"sha256", ticket->sha256},
             {"purpose", ticket->purpose},
             {"size_bytes", ticket->size_bytes},
             {"if_missing", ticket->if_missing},
             {"expires_at", ticket->expires_at},
             {"max_chunk_bytes", ticket->max_chunk_bytes}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleHostPath(
    const std::string& db_path,
    const HttpRequest& request) const {
  const std::string remainder =
      request.path.substr(std::string("/api/v1/hostd/hosts/").size());
  if (remainder.empty()) {
    return support_.build_json_response(404, json{{"status", "not_found"}}, {});
  }
  const auto revoke_pos = remainder.find("/revoke");
  if (revoke_pos != std::string::npos &&
      revoke_pos + std::string("/revoke").size() == remainder.size()) {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    const std::string node_name = remainder.substr(0, revoke_pos);
    try {
      const json body = ParseJsonBody(request);
      const std::optional<std::string> message =
          body.contains("message") && body["message"].is_string()
              ? std::make_optional(body["message"].get<std::string>())
              : std::nullopt;
      const auto service =
          naim::controller::HostRegistryService(db_path, support_.host_registry_event_sink());
      return support_.build_json_response(
          200,
          naim::controller::BuildControllerActionPayload(
              naim::controller::RunControllerActionResult(
                  "revoke-hostd",
                  [&]() { return service.RevokeHost(node_name, message); })),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }
  const auto rotate_pos = remainder.find("/rotate-key");
  if (rotate_pos != std::string::npos &&
      rotate_pos + std::string("/rotate-key").size() == remainder.size()) {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    const std::string node_name = remainder.substr(0, rotate_pos);
    try {
      const json body = ParseJsonBody(request);
      const std::string public_key_base64 =
          body.value("public_key_base64", std::string{});
      if (public_key_base64.empty()) {
        return support_.build_json_response(
            400,
            json{{"status", "bad_request"},
                 {"message", "missing required field 'public_key_base64'"}},
            {});
      }
      const std::optional<std::string> message =
          body.contains("message") && body["message"].is_string()
              ? std::make_optional(body["message"].get<std::string>())
              : std::nullopt;
      const auto service =
          naim::controller::HostRegistryService(db_path, support_.host_registry_event_sink());
      return support_.build_json_response(
          200,
          naim::controller::BuildControllerActionPayload(
              naim::controller::RunControllerActionResult(
                  "rotate-hostd-key",
                  [&]() {
                    return service.RotateHostKey(
                        node_name, public_key_base64, message);
                  })),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }
  const auto reset_onboarding_pos = remainder.find("/reset-onboarding");
  if (reset_onboarding_pos != std::string::npos &&
      reset_onboarding_pos + std::string("/reset-onboarding").size() == remainder.size()) {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    const std::string node_name = remainder.substr(0, reset_onboarding_pos);
    try {
      const json body = ParseJsonBody(request);
      const std::optional<std::string> message =
          body.contains("message") && body["message"].is_string()
              ? std::make_optional(body["message"].get<std::string>())
              : std::nullopt;
      const auto service =
          naim::controller::HostRegistryService(db_path, support_.host_registry_event_sink());
      return support_.build_json_response(
          200,
          service.ResetHostOnboardingPayload(node_name, message),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          409,
          json{{"status", "conflict"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }
  const auto storage_role_pos = remainder.find("/storage-role");
  if (storage_role_pos != std::string::npos &&
      storage_role_pos + std::string("/storage-role").size() == remainder.size()) {
    if (request.method != "POST") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    const std::string node_name = remainder.substr(0, storage_role_pos);
    try {
      const json body = ParseJsonBody(request);
      std::optional<bool> enabled;
      if (body.contains("enabled") && body["enabled"].is_boolean()) {
        enabled = body["enabled"].get<bool>();
      } else if (const auto query_enabled = FindQueryStringValue(request, "enabled");
                 query_enabled.has_value()) {
        if (*query_enabled == "true" || *query_enabled == "1" ||
            *query_enabled == "enabled") {
          enabled = true;
        } else if (*query_enabled == "false" || *query_enabled == "0" ||
                   *query_enabled == "disabled") {
          enabled = false;
        }
      }
      if (!enabled.has_value()) {
        return support_.build_json_response(
            400,
            json{{"status", "bad_request"},
                 {"message", "missing required boolean field or query "
                             "parameter 'enabled'"}},
            {});
      }
      std::optional<std::string> message;
      if (body.contains("message") && body["message"].is_string()) {
        message = body["message"].get<std::string>();
      } else {
        message = FindQueryStringValue(request, "message");
      }
      const auto service =
          naim::controller::HostRegistryService(db_path, support_.host_registry_event_sink());
      return support_.build_json_response(
          200,
          service.SetHostStorageRolePayload(
              node_name,
              *enabled,
              message),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          409,
          json{{"status", "conflict"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }
  const auto pool_pos = remainder.find("/pool");
  if (pool_pos != std::string::npos && pool_pos + std::string("/pool").size() == remainder.size()) {
    if (request.method != "POST") {
      return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
    }
    const std::string node_name = remainder.substr(0, pool_pos);
    try {
      const json body = ParseJsonBody(request);
      if (!body.contains("pool") || !(body["pool"].is_string() || body["pool"].is_null())) {
        return support_.build_json_response(
            400,
            json{{"status", "bad_request"},
                 {"message", "missing required field 'pool' (string, or null to remove)"}},
            {});
      }
      const std::string pool = body["pool"].is_null() ? "" : body["pool"].get<std::string>();
      const auto service =
          naim::controller::HostRegistryService(db_path, support_.host_registry_event_sink());
      return support_.build_json_response(200, service.SetHostPoolPayload(node_name, pool), {});
    } catch (const std::invalid_argument& error) {
      return support_.build_json_response(
          400, json{{"status", "bad_request"}, {"message", error.what()}}, {});
    } catch (const std::out_of_range& error) {
      return support_.build_json_response(
          404, json{{"status", "not_found"}, {"message", error.what()}}, {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"}, {"message", error.what()}, {"path", request.path}},
          {});
    }
  }
  return support_.build_json_response(404, json{{"status", "not_found"}}, {});
}

HttpResponse HostdHttpService::HandleSessionOpen(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    const json body = ParseJsonBody(request);
    const std::string node_name = body.value("node_name", std::string{});
    if (node_name.empty()) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required field 'node_name'"}},
          {});
    }
    HostdRequestContext context(support_, db_path);
    auto current = context.store().LoadRegisteredHost(node_name);
    if (!current.has_value()) {
      return context.Json(
          404,
          json{{"status", "not_found"},
               {"message", "host node is not registered"}});
    }
    const std::string timestamp = body.value("timestamp", std::string{});
    const std::string nonce = body.value("nonce", std::string{});
    const std::string signature = body.value("signature", std::string{});
    if (timestamp.empty() || nonce.empty() || signature.empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required session handshake fields"}});
    }
    if (current->public_key_base64.empty()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "registered host is missing public key"}});
    }
    try {
      const auto request_time = static_cast<std::time_t>(std::stoll(timestamp));
      const auto now = std::time(nullptr);
      const auto age = now >= request_time ? now - request_time : request_time - now;
      if (age > 60) {
        return context.Json(
            403,
            json{{"status", "forbidden"},
                 {"message", "host session timestamp is outside the allowed window"}});
      }
    } catch (const std::exception&) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "host session timestamp must be Unix epoch seconds"}});
    }
    const auto client = body.value("client_id", std::string{});
    if (client.size() != 32 ||
        !std::all_of(client.begin(), client.end(), [](unsigned char c) {
          return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }))
      return context.Json(
          400, {{"message", "A signed worker client identifier is required."}});
    if ((body.contains("force_rekey") &&
         !body.at("force_rekey").is_boolean()) ||
        (body.contains("supports_session_resume") &&
         !body.at("supports_session_resume").is_boolean()))
      return context.Json(
          400, {{"message", "Worker session options must be boolean."}});
    const bool force_rekey = body.value("force_rekey", false);
    const bool supports_session_resume =
        body.value("supports_session_resume", true);
    const std::string signed_message =
        naim::HostSessionOpenMessage(node_name, client, timestamp, nonce,
                                     force_rekey, supports_session_resume);
    if (!naim::VerifyDetachedBase64(
            signed_message, signature, current->public_key_base64)) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid host session signature"}});
    }
    if (!context.store().ConsumeHostSessionNonce(
            node_name, nonce, support_.sql_timestamp_after_seconds(120))) {
      return context.Json(
          409,
          json{{"status", "conflict"},
               {"message", "host session nonce was already used"}});
    }
    const auto session = naim::controller::HostdSessionStore(db_path).Open(
        node_name, current->public_key_base64, client,
        force_rekey || !supports_session_resume,
        support_.utc_now_sql_timestamp(),
        support_.sql_timestamp_after_seconds(600),
        body.value("status_message", std::string("session opened")));
    current = context.store().LoadRegisteredHost(node_name);
    return context.Json(200,
                        json{
                            {"service", "naim-controller"},
                            {"node_name", node_name},
                            {"session_state", current->session_state},
                            {"last_session_at", current->last_session_at},
                            {"session_token", session.token},
                            {"controller_public_key_fingerprint",
                             current->controller_public_key_fingerprint},
                            {"host_sequence", session.request_sequence},
                            {"controller_sequence", session.response_sequence},
                        });
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleSessionHeartbeat(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto current = *authenticated;
    const json decrypted =
        context.ParseEncryptedBody(request, &current, "session/heartbeat");
    const std::string node_name =
        decrypted.value("node_name", current.node_name);
    if (node_name.empty() || node_name != current.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "node mismatch for host heartbeat"}});
    }
    current.session_state =
        decrypted.value("session_state", std::string("connected"));
    current.last_heartbeat_at = support_.utc_now_sql_timestamp();
    current.last_session_at = current.last_heartbeat_at;
    current.status_message =
        decrypted.value("status_message", std::string("heartbeat"));
    context.UpdateHeartbeat(current);
    if (decrypted.contains("link_address") &&
        decrypted.at("link_address").is_string()) {
      const std::string link_address =
          decrypted.at("link_address").get<std::string>();
      json capabilities = ParseCapabilitiesJson(current.capabilities_json);
      if (IsUsableLinkAddress(link_address) &&
          capabilities.value("link_address", json()) != json(link_address)) {
        capabilities["link_address"] = link_address;
        current.capabilities_json = capabilities.dump();
        context.UpdateInventory(current);
      }
    }
    return context.EncryptedResponse(
        &current,
        "session/heartbeat",
        json{
            {"service", "naim-controller"},
            {"node_name", node_name},
            {"session_state", current.session_state},
            {"last_heartbeat_at", current.last_heartbeat_at},
        });
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleNextAssignment(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  std::optional<naim::HostAssignment> claimed_assignment;
  try {
    HostdRequestContext context(support_, db_path);
    std::optional<std::string> node_name;
    std::optional<naim::RegisteredHostRecord> authenticated;
    int wait_ms = 15000;
    std::string preferred_control_transport = "http-long-poll";
    authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json decrypted =
        context.ParseEncryptedBody(request, &host, "assignments/next");
    node_name = decrypted.contains("node_name")
                    ? std::optional<std::string>(
                          decrypted.value("node_name", std::string{}))
                    : node_name;
    wait_ms = std::clamp(
        decrypted.value("wait_ms", wait_ms),
        1000,
        naim::host_protocol_limits::kAssignmentLongPollMaximumMs);
    preferred_control_transport = decrypted.value(
        "preferred_control_transport",
        preferred_control_transport);
    if (preferred_control_transport != "http-long-poll") {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "hostd assignment protocol requires http-long-poll"}});
    }
    authenticated = host;
    if (!node_name.has_value() || node_name->empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required query parameter 'node'"}});
    }
    if (*node_name != host.node_name) {
      return context.Json(
          403, {{"status", "forbidden"},
                {"message",
                 "Assignment node must match the authenticated worker."}});
    }
    std::optional<naim::HostAssignment> assignment;
    const auto started_at = std::chrono::steady_clock::now();
    do {
      assignment = context.store().ClaimNextHostAssignment(
          *node_name, decrypted.value("control_only", false),
          decrypted.value("workspace_release_allowed", true),
          decrypted.value("busy_plane", std::string{}),
          decrypted.value("download_allowed", true));
      if (assignment.has_value()) {
        claimed_assignment = assignment;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    } while (std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - started_at)
                 .count() < wait_ms);
    const auto waited_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started_at)
            .count());
    const json payload{
        {"service", "naim-controller"},
        {"node_name", *node_name},
        {"transport_mode", "http-long-poll"},
        {"preferred_control_transport", preferred_control_transport},
        {"wait_ms", wait_ms},
        {"waited_ms", waited_ms},
        {"assignment",
         assignment.has_value() ? BuildAssignmentPayloadItem(*assignment)
                                : json(nullptr)},
    };
    auto response_host = *authenticated;
    return context.EncryptedResponse(&response_host, "assignments/next", payload);
  } catch (const std::exception& error) {
    if (claimed_assignment.has_value()) {
      try {
        naim::ControllerStore store(db_path);
        store.Initialize();
        store.TransitionClaimedHostAssignment(
            claimed_assignment->id,
            naim::HostAssignmentStatus::Pending,
            "assignment claim response failed before delivery: " +
                std::string(error.what()));
      } catch (...) {
      }
    }
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleAssignmentAction(
    const std::string& db_path,
    const HttpRequest& request) const {
  const std::string remainder =
      request.path.substr(std::string("/api/v1/hostd/assignments/").size());
  const auto slash = remainder.find('/');
  if (slash == std::string::npos) {
    return support_.build_json_response(404, json{{"status", "not_found"}}, {});
  }
  const int assignment_id = std::stoi(remainder.substr(0, slash));
  const std::string action = remainder.substr(slash + 1);
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto assignment = context.store().LoadHostAssignment(assignment_id);
    if (!assignment.has_value()) {
      return context.Json(
          404,
          json{{"status", "not_found"}, {"message", "assignment not found"}});
    }
    const auto authenticated =
        context.Authenticate(request, assignment->node_name);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body = context.ParseEncryptedBody(
        request,
        &host,
        "assignments/" + std::to_string(assignment_id) + "/" + action);
    const std::string status_message =
        body.value("status_message", std::string{});
    if (action == "progress") {
      if (body.value("control_poll", false)) {
        bool may_continue = false;
        if (assignment->assignment_type == "model-training-run" &&
            assignment->status == naim::HostAssignmentStatus::Claimed) {
          const auto payload = json::parse(assignment->desired_state_json);
          const auto job = context.store().LoadModelTrainingJob(payload.at("job_id"));
          may_continue = job && job->node_name == host.node_name &&
                         naim::MaySaveTrainingResults(
                             *assignment, *job,
                             body.value("saving_completed_work", false));
          if (may_continue)
            may_continue = context.store().RenewHostAssignmentLease(assignment_id);
        }
        if (assignment->assignment_type == "model-library-download" &&
            assignment->status == naim::HostAssignmentStatus::Claimed) {
          const auto job =
              context.store().LoadModelLibraryDownloadJob(AssignmentJobId(*assignment));
          may_continue = job && !ModelLibraryService::IsStopRequested(*job);
        }
        return context.EncryptedResponse(
            &host, "assignments/" + std::to_string(assignment_id) + "/progress",
            json{{"continue", may_continue},
                 {"closed", naim::TrainingAssignmentClosed(*assignment)},
                 {"assignment_id", assignment_id}});
      }
      if (assignment->assignment_type == "model-training-run" &&
          assignment->status == naim::HostAssignmentStatus::Claimed) {
        const auto payload = json::parse(assignment->desired_state_json);
        const auto config = payload.value("training_config", json::object());
        if (config.contains("gpu_lease_id")) {
          if (config.contains("controller_budget_source"))
            naim::controller::TrainingControllerChecks(db_path, "")
                .WorkerBudget(host.node_name, assignment_id,
                              {{"action", "renew_queued"},
                               {"assignment_id", assignment_id},
                               {"lease_id", config.at("gpu_lease_id")}});
          else
            naim::controller::TrainingBudgetLedger(db_path).RenewQueued(
                config.at("gpu_lease_id"), assignment_id, host.node_name,
                payload.at("job_id"));
        }
      }
      if (body.value("lease_only", false)) {
        const bool updated = context.store().RenewHostAssignmentLease(assignment_id);
        return context.EncryptedResponse(&host,
            "assignments/" + std::to_string(assignment_id) + "/progress",
            json{{"service", "naim-controller"}, {"updated", updated}, {"assignment_id", assignment_id}});
      }
      const bool already_completed_training = assignment->status == naim::HostAssignmentStatus::Applied &&
          (assignment->assignment_type == "model-training-run" || assignment->assignment_type == "model-training-inspect");
      const bool updated = already_completed_training ||
          context.store().UpdateHostAssignmentProgress(assignment_id, body.dump());
      if (updated && assignment->assignment_type == "model-library-download") {
        const std::string job_id = AssignmentJobId(*assignment);
        if (!job_id.empty()) {
          if (auto job = context.store().LoadModelLibraryDownloadJob(job_id);
              job.has_value()) {
            if (!ModelLibraryService::IsStopRequested(*job)) job->status = "running";
            job->phase = body.value("phase", std::string("running"));
            job->current_item = body.value("detail", std::string{});
            if (body.contains("bytes_done") && body["bytes_done"].is_number_integer()) {
              job->bytes_done = body["bytes_done"].get<std::int64_t>();
            }
            if (body.contains("bytes_total") && body["bytes_total"].is_number_integer()) {
              job->bytes_total = body["bytes_total"].get<std::int64_t>();
            }
            job->updated_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
            context.store().UpsertModelLibraryDownloadJob(*job);
          }
        }
      }
      if (updated && !already_completed_training && assignment->assignment_type == "model-training-run") {
        UpdateTrainingJobFromAssignmentProgress(context.store(), *assignment, body);
      }
      return context.EncryptedResponse(
          &host,
          "assignments/" + std::to_string(assignment_id) + "/progress",
          json{{"service", "naim-controller"},
               {"updated", updated},
               {"assignment_id", assignment_id}});
    }
    if (action == "applied") {
      const bool updated = (assignment->status == naim::HostAssignmentStatus::Applied &&
          (assignment->assignment_type == "model-training-run" || assignment->assignment_type == "model-training-inspect")) ||
          context.store().TransitionClaimedHostAssignment(assignment_id, naim::HostAssignmentStatus::Applied, status_message);
      if (updated && assignment->assignment_type == "model-library-download") {
        const json assignment_payload =
            json::parse(assignment->desired_state_json, nullptr, false);
        const std::string job_id =
            assignment_payload.is_object()
                ? assignment_payload.value("job_id", std::string{})
                : std::string{};
        if (!job_id.empty()) {
          if (auto job = context.store().LoadModelLibraryDownloadJob(job_id);
              job.has_value()) {
            job->status = "completed";
            job->phase = "completed";
            job->current_item.clear();
            job->error_message.clear();
            if (job->bytes_total.has_value()) {
              job->bytes_done = *job->bytes_total;
            }
            job->updated_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
            context.store().UpsertModelLibraryDownloadJob(*job);
          }
        }
      }
      if (updated && assignment->assignment_type == "model-library-delete") {
        ModelLibraryService::ApplyRemoteDeleteResult(
            context.store(), *assignment, true, status_message);
      }
      if (updated && assignment->assignment_type == "model-training-run") {
        CompleteTrainingJobFromAssignment(
            context.store(),
            *assignment,
            "completed",
            "completed",
            status_message.empty() ? "training job completed" : status_message);
      }
      if (updated && assignment->assignment_type == "apply-node-state") {
        const auto plane_assignments = context.store().LoadHostAssignments(
            std::nullopt, std::nullopt, assignment->plane_name);
        const auto latest_assignments_by_node =
            BuildLatestPlaneAssignmentsByNode(plane_assignments);
        const bool converged_generation = std::all_of(
            latest_assignments_by_node.begin(),
            latest_assignments_by_node.end(),
            [&](const auto& entry) {
              const auto& candidate = entry.second;
              if (candidate.assignment_type != "apply-node-state" ||
                  candidate.desired_generation != assignment->desired_generation) {
                return true;
              }
              return candidate.status == naim::HostAssignmentStatus::Applied ||
                     candidate.status == naim::HostAssignmentStatus::Superseded;
            });
        if (converged_generation) {
          context.store().UpdatePlaneAppliedGeneration(
              assignment->plane_name, assignment->desired_generation);
        }
      }
      return context.EncryptedResponse(
          &host,
          "assignments/" + std::to_string(assignment_id) + "/applied",
          json{{"service", "naim-controller"},
               {"updated", updated},
               {"assignment_id", assignment_id}});
    }
    if (action == "failed") {
      const bool retry = body.value("retry", false);
      const bool updated = retry
                               ? context.store().TransitionClaimedHostAssignment(
                                     assignment_id,
                                     naim::HostAssignmentStatus::Pending,
                                     status_message)
                               : context.store().TransitionClaimedHostAssignment(
                                     assignment_id,
                                     naim::HostAssignmentStatus::Failed,
                                     status_message);
      if (updated && assignment->assignment_type == "model-library-download" && !retry) {
        const std::string job_id = AssignmentJobId(*assignment);
        if (!job_id.empty()) {
          if (auto job = context.store().LoadModelLibraryDownloadJob(job_id);
              job.has_value()) {
            // A stopped download keeps its partial files and can be resumed.
            const bool stopped = ModelLibraryService::IsStopRequested(*job);
            job->status = stopped ? "stopped" : "failed";
            job->phase = job->status;
            job->error_message = stopped ? std::string{} : status_message;
            job->updated_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
            context.store().UpsertModelLibraryDownloadJob(*job);
          }
        }
      }
      if (updated && assignment->assignment_type == "model-library-delete" && !retry) {
        ModelLibraryService::ApplyRemoteDeleteResult(
            context.store(), *assignment, false, status_message);
      }
      if (updated && assignment->assignment_type == "model-training-run" && !retry) {
        CompleteTrainingJobFromAssignment(
            context.store(),
            *assignment,
            "failed",
            "failed",
            status_message.empty() ? "training job failed" : status_message);
      }
      return context.EncryptedResponse(
          &host,
          "assignments/" + std::to_string(assignment_id) + "/failed",
          json{{"service", "naim-controller"},
               {"updated", updated},
               {"assignment_id", assignment_id},
               {"retry", retry}});
    }
    return context.Json(404, json{{"status", "not_found"}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
	        {});
	  }
	}

HttpResponse HostdHttpService::HandleModelArtifactChunkRequest(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "model-artifacts/chunks/request");
    const std::string requester_node_name =
        body.value("requester_node_name", host.node_name);
    if (requester_node_name != host.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "requester_node_name does not match host session"}});
    }
    const std::string source_path = NormalizePathString(
        std::filesystem::path(body.value("source_path", std::string{})));
    const std::string requested_source_node_name =
        body.value("source_node_name", std::string{});
    const auto source_node_name = ResolveModelArtifactSourceNode(
        support_,
        context.store(),
        requested_source_node_name,
        source_path);
    if (!source_node_name.has_value()) {
      return context.EncryptedResponse(
          &host,
          "model-artifacts/chunks/request",
          json{{"service", "naim-controller"},
               {"status", "not_found"},
               {"message", "model artifact source node not found or not eligible"}});
    }

    const std::uintmax_t offset =
        body.contains("offset") && body.at("offset").is_number_unsigned()
            ? body.at("offset").get<std::uintmax_t>()
            : std::uintmax_t{0};
    std::uintmax_t max_bytes =
        body.contains("max_bytes") && body.at("max_bytes").is_number_unsigned()
            ? body.at("max_bytes").get<std::uintmax_t>()
            : kMaxModelArtifactChunkBytes;
    if (max_bytes == 0 || max_bytes > kMaxModelArtifactChunkBytes) {
      max_bytes = kMaxModelArtifactChunkBytes;
    }

    const std::string transfer_id = naim::RandomTokenBase64(18);
    const std::string plane_name = "model-transfer:" + transfer_id;
    naim::HostAssignment assignment;
    assignment.node_name = *source_node_name;
    assignment.plane_name = plane_name;
    assignment.desired_generation = 0;
    assignment.max_attempts = 3;
    assignment.assignment_type = "model-artifact-read-chunk";
    assignment.desired_state_json =
        json{{"transfer_id", transfer_id},
             {"requester_node_name", requester_node_name},
             {"source_node_name", *source_node_name},
             {"source_path", source_path},
             {"offset", offset},
             {"max_bytes", max_bytes}}
            .dump();
    assignment.artifacts_root = source_path;
    assignment.status_message = "queued model artifact chunk read";
    assignment.progress_json =
        json{{"phase", "queued"},
             {"title", "Model artifact chunk queued"},
             {"detail", "Waiting for storage node to read the model artifact chunk."},
             {"percent", 0}}
            .dump();
    context.store().EnqueueHostAssignments({assignment}, "");

    int assignment_id = 0;
    for (const auto& candidate :
         context.store().LoadHostAssignments(
             std::make_optional<std::string>(*source_node_name),
             std::nullopt,
             std::make_optional<std::string>(plane_name))) {
      const json desired =
          json::parse(candidate.desired_state_json, nullptr, false);
      if (desired.is_object() && desired.value("transfer_id", std::string{}) == transfer_id) {
        assignment_id = candidate.id;
        break;
      }
    }
    if (assignment_id <= 0) {
      return context.EncryptedResponse(
          &host,
          "model-artifacts/chunks/request",
          json{{"service", "naim-controller"},
               {"status", "internal_error"},
               {"message", "failed to resolve queued model artifact assignment"}});
    }
    return context.EncryptedResponse(
        &host,
        "model-artifacts/chunks/request",
        json{{"service", "naim-controller"},
             {"status", "queued"},
             {"assignment_id", assignment_id},
             {"transfer_id", transfer_id},
             {"source_node_name", *source_node_name},
             {"source_path", source_path},
             {"offset", offset},
             {"max_bytes", max_bytes}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleModelArtifactChunkPoll(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "model-artifacts/chunks/poll");
    const std::string requester_node_name =
        body.value("requester_node_name", host.node_name);
    if (requester_node_name != host.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "requester_node_name does not match host session"}});
    }
    const int assignment_id = body.value("assignment_id", 0);
    const auto assignment = context.store().LoadHostAssignment(assignment_id);
    if (!assignment.has_value() ||
        assignment->assignment_type != "model-artifact-read-chunk") {
      return context.EncryptedResponse(
          &host,
          "model-artifacts/chunks/poll",
          json{{"service", "naim-controller"},
               {"status", "not_found"},
               {"message", "model artifact chunk assignment not found"}});
    }
    const json desired =
        json::parse(assignment->desired_state_json, nullptr, false);
    if (!desired.is_object() ||
        desired.value("requester_node_name", std::string{}) != requester_node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "model artifact chunk assignment "
                                           "belongs to another requester"}});
    }
    json progress = json::object();
    if (!assignment->progress_json.empty()) {
      progress = json::parse(assignment->progress_json, nullptr, false);
      if (!progress.is_object()) {
        progress = json::object();
      }
    }
    return context.EncryptedResponse(
        &host,
        "model-artifacts/chunks/poll",
        json{{"service", "naim-controller"},
             {"status", naim::ToString(assignment->status)},
             {"assignment_id", assignment->id},
             {"source_node_name", assignment->node_name},
             {"status_message", assignment->status_message},
             {"progress", progress}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleModelArtifactManifestRequest(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "model-artifacts/manifest/request");
    const std::string requester_node_name =
        body.value("requester_node_name", host.node_name);
    if (requester_node_name != host.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "requester_node_name does not match host session"}});
    }

    const std::vector<std::string> source_paths = ParseRequestedSourcePaths(body);
    if (source_paths.empty()) {
      return context.EncryptedResponse(
          &host,
          "model-artifacts/manifest/request",
          json{{"service", "naim-controller"},
               {"status", "bad_request"},
               {"message", "model artifact manifest request is missing source_paths"}});
    }

    const std::string requested_source_node_name =
        body.value("source_node_name", std::string{});
    const auto source_node_name = ResolveModelArtifactSourceNode(
        support_,
        context.store(),
        requested_source_node_name,
        source_paths.front());
    if (!source_node_name.has_value()) {
      return context.EncryptedResponse(
          &host,
          "model-artifacts/manifest/request",
          json{{"service", "naim-controller"},
               {"status", "not_found"},
               {"message", "model artifact source node not found or not eligible"}});
    }
    const auto source_host = context.store().LoadRegisteredHost(*source_node_name);
    const bool all_paths_allowed =
        source_host.has_value() &&
        std::all_of(
            source_paths.begin(),
            source_paths.end(),
            [&](const std::string& source_path) {
              return HostCanServeModelArtifactPath(support_, *source_host, source_path);
            });
    if (!all_paths_allowed) {
      return context.EncryptedResponse(
          &host,
          "model-artifacts/manifest/request",
          json{{"service", "naim-controller"},
               {"status", "not_found"},
               {"message", "one or more model artifact source paths are not eligible"}});
    }

    const std::string transfer_id = naim::RandomTokenBase64(18);
    const std::string plane_name = "model-manifest:" + transfer_id;
    naim::HostAssignment assignment;
    assignment.node_name = *source_node_name;
    assignment.plane_name = plane_name;
    assignment.desired_generation = 0;
    assignment.max_attempts = 3;
    assignment.assignment_type = "model-artifact-build-manifest";
    assignment.desired_state_json =
        json{{"transfer_id", transfer_id},
             {"requester_node_name", requester_node_name},
             {"source_node_name", *source_node_name},
             {"source_paths", source_paths}}
            .dump();
    assignment.artifacts_root = source_paths.front();
    assignment.status_message = "queued model artifact manifest build";
    assignment.progress_json =
        json{{"phase", "queued"},
             {"title", "Model artifact manifest queued"},
             {"detail", "Waiting for storage node to build the model artifact manifest."},
             {"percent", 0}}
            .dump();
    context.store().EnqueueHostAssignments({assignment}, "");

    int assignment_id = 0;
    for (const auto& candidate :
         context.store().LoadHostAssignments(
             std::make_optional<std::string>(*source_node_name),
             std::nullopt,
             std::make_optional<std::string>(plane_name))) {
      const json desired =
          json::parse(candidate.desired_state_json, nullptr, false);
      if (desired.is_object() && desired.value("transfer_id", std::string{}) == transfer_id) {
        assignment_id = candidate.id;
        break;
      }
    }
    if (assignment_id <= 0) {
      return context.EncryptedResponse(
          &host,
          "model-artifacts/manifest/request",
          json{{"service", "naim-controller"},
               {"status", "internal_error"},
               {"message", "failed to resolve queued model artifact manifest assignment"}});
    }
    return context.EncryptedResponse(
        &host,
        "model-artifacts/manifest/request",
        json{{"service", "naim-controller"},
             {"status", "queued"},
             {"assignment_id", assignment_id},
             {"transfer_id", transfer_id},
             {"source_node_name", *source_node_name},
             {"source_paths", source_paths}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleModelArtifactManifestPoll(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "model-artifacts/manifest/poll");
    const std::string requester_node_name =
        body.value("requester_node_name", host.node_name);
    if (requester_node_name != host.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "requester_node_name does not match host session"}});
    }
    const int assignment_id = body.value("assignment_id", 0);
    const auto assignment = context.store().LoadHostAssignment(assignment_id);
    if (!assignment.has_value() ||
        assignment->assignment_type != "model-artifact-build-manifest") {
      return context.EncryptedResponse(
          &host,
          "model-artifacts/manifest/poll",
          json{{"service", "naim-controller"},
               {"status", "not_found"},
               {"message", "model artifact manifest assignment not found"}});
    }
    const json desired =
        json::parse(assignment->desired_state_json, nullptr, false);
    if (!desired.is_object() ||
        desired.value("requester_node_name", std::string{}) != requester_node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "model artifact manifest assignment "
                                           "belongs to another requester"}});
    }
    json progress = json::object();
    if (!assignment->progress_json.empty()) {
      progress = json::parse(assignment->progress_json, nullptr, false);
      if (!progress.is_object()) {
        progress = json::object();
      }
    }
    return context.EncryptedResponse(
        &host,
        "model-artifacts/manifest/poll",
        json{{"service", "naim-controller"},
             {"status", naim::ToString(assignment->status)},
             {"assignment_id", assignment->id},
             {"source_node_name", assignment->node_name},
             {"status_message", assignment->status_message},
             {"progress", progress}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleObservations(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "observations/upsert");
    const auto observation = ParseHostObservationPayload(body);
    if (observation.node_name.empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required field 'node_name'"}});
    }
    if (host.node_name != observation.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "node mismatch for host observation"}});
    }
    const auto runtime = body.value("runtime_capabilities", json::object());
    if (!runtime.is_object())
      throw std::invalid_argument("runtime capabilities must be an object");
    json protocols = json::object();
    for (const auto *key :
         {"training_executor", "reader_checkpoint_comparison",
          "training_credentials", "training_storage_browser", "training_upload",
          "training_budget", "training_artifact_files",
          "training_workspace_release", "training_unpublished_work_release",
          "training_artifact_cleanup", "training_input_cache",
          "training_workspace_inspection"}) {
      const auto version = runtime.value(key, json(0));
      const int maximum =
          std::string_view(key) == "training_input_cache" ? 2 : 1;
      if ((!version.is_number_unsigned() && !version.is_number_integer()) ||
          version < 0 || version > maximum)
        throw std::invalid_argument(std::string(key) +
                                    " protocol must be between 0 and " +
                                    std::to_string(maximum));
      protocols[key] = version;
    }
    context.store().UpsertHostObservation(observation);
    UpsertPeerLinksFromObservation(&context.store(), observation);
    if (auto current = context.store().LoadRegisteredHost(observation.node_name);
        current.has_value()) {
      const auto inventory = BuildInventorySummary(*current, observation);
      const auto [derived_role, role_reason] = DeriveRole(inventory);
      current->derived_role = derived_role;
      current->role_reason = role_reason;
      current->last_inventory_scan_at = support_.utc_now_sql_timestamp();
      auto capabilities = MergeCapabilities(current->capabilities_json, inventory);
      capabilities["runtime_capabilities"] = protocols;
      current->capabilities_json = capabilities.dump();
      context.UpdateInventory(*current);
    }
    return context.EncryptedResponse(
        &host,
        "observations/upsert",
        json{{"service", "naim-controller"},
             {"node_name", observation.node_name},
             {"updated", true}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleTelemetry(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "telemetry/upsert");
    const auto frame = naim::DeserializeHostTelemetryFrameJson(body.dump());
    if (frame.node_name.empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "missing required field 'node_name'"}});
    }
    if (host.node_name != frame.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "node mismatch for host telemetry"}});
    }
    const bool updated = naim::controller::TelemetryLiveStore::Instance().Upsert(frame);
    return context.EncryptedResponse(
        &host,
        "telemetry/upsert",
        json{{"service", "naim-controller"},
             {"node_name", frame.node_name},
             {"updated", updated},
             {"sequence", frame.sequence}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleEvents(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body = context.ParseEncryptedBody(request, &host, "events/append");
    const std::string node_name = body.value("node_name", std::string{});
    if (!node_name.empty() && node_name != host.node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "node mismatch for event append"}});
    }
    context.store().AppendEvent(naim::EventRecord{
        0,
        body.value("plane_name", std::string{}),
        body.value("node_name", std::string{}),
        body.value("worker_name", std::string{}),
        body.contains("assignment_id") && !body.at("assignment_id").is_null()
            ? std::optional<int>(body.at("assignment_id").get<int>())
            : std::nullopt,
        body.contains("rollout_action_id") &&
                !body.at("rollout_action_id").is_null()
            ? std::optional<int>(body.at("rollout_action_id").get<int>())
            : std::nullopt,
        body.value("category", std::string{}),
        body.value("event_type", std::string{}),
        body.value("severity", std::string("info")),
        body.value("message", std::string{}),
        body.value("payload_json", std::string("{}")),
        "",
    });
    return context.EncryptedResponse(
        &host,
        "events/append",
        json{{"service", "naim-controller"}, {"appended", true}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleDiskRuntimeState(
    const std::string& db_path,
    const HttpRequest& request) const {
  try {
    HostdRequestContext context(support_, db_path);
    if (request.method == "GET") {
      const auto disk_name = FindQueryStringValue(request, "disk_name");
      const auto node_name = FindQueryStringValue(request, "node");
      if (!disk_name.has_value() || !node_name.has_value()) {
        return context.Json(
            400,
            json{{"status", "bad_request"},
                 {"message",
                  "missing required query parameters 'disk_name' and 'node'"}});
      }
      const auto authenticated = context.Authenticate(request, *node_name);
      if (!authenticated.has_value()) {
        return context.Json(
            403,
            json{{"status", "forbidden"},
                 {"message", "invalid or missing host session"}});
      }
      const auto runtime_state =
          context.store().LoadDiskRuntimeState(*disk_name, *node_name);
      return context.Json(
          200,
          json{{"service", "naim-controller"},
               {"runtime_state",
                runtime_state.has_value()
                    ? BuildDiskRuntimeStatePayloadItem(*runtime_state)
                    : json(nullptr)}});
    }
    if (request.method == "POST") {
      const auto authenticated = context.Authenticate(request);
      if (!authenticated.has_value()) {
        return context.Json(
            403,
            json{{"status", "forbidden"},
                 {"message", "invalid or missing host session"}});
      }
      auto host = *authenticated;
      const json body = context.ParseEncryptedBody(
          request, &host, "disk-runtime-state/upsert");
      const auto runtime_state = ParseDiskRuntimeStatePayload(body);
      if (runtime_state.disk_name.empty() || runtime_state.node_name.empty()) {
        return context.Json(
            400,
            json{{"status", "bad_request"},
                 {"message",
                  "missing required fields 'disk_name' and 'node_name'"}});
      }
      if (host.node_name != runtime_state.node_name) {
        return context.Json(
            403,
            json{{"status", "forbidden"},
                 {"message", "node mismatch for disk runtime state"}});
      }
      context.store().UpsertDiskRuntimeState(runtime_state);
      return context.EncryptedResponse(
          &host,
          "disk-runtime-state/upsert",
          json{{"service", "naim-controller"},
               {"updated", true},
               {"disk_name", runtime_state.disk_name}});
    }
    return context.Json(405, json{{"status", "method_not_allowed"}});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleDiskRuntimeStateLoad(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.method != "POST") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated.has_value()) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "invalid or missing host session"}});
    }
    auto host = *authenticated;
    const json body =
        context.ParseEncryptedBody(request, &host, "disk-runtime-state/load");
    const std::string disk_name = body.value("disk_name", std::string{});
    const std::string node_name = body.value("node_name", std::string{});
    if (disk_name.empty() || node_name.empty()) {
      return context.Json(
          400,
          json{{"status", "bad_request"},
               {"message", "missing disk_name or node_name"}});
    }
    if (host.node_name != node_name) {
      return context.Json(
          403,
          json{{"status", "forbidden"},
               {"message", "node mismatch for disk runtime load"}});
    }
    const auto runtime_state =
        context.store().LoadDiskRuntimeState(disk_name, node_name);
    return context.EncryptedResponse(
        &host,
        "disk-runtime-state/load",
        json{
            {"service", "naim-controller"},
            {"runtime_state",
             runtime_state.has_value()
                 ? BuildDiskRuntimeStatePayloadItem(*runtime_state)
                 : json(nullptr)},
        });
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", error.what()},
             {"path", request.path}},
        {});
  }
}

HttpResponse HostdHttpService::HandleTrainingUploadExchange(
    const std::string& db_path, const HttpRequest& request) const {
  if (request.method != "POST")
    return support_.build_json_response(405, {{"message", "Use POST for an upload exchange."}}, {});
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated)
      return context.Json(403, {{"message", "Invalid or missing storage node session."}});
    auto host = *authenticated;
    if (!json::parse(request.body).value("encrypted", false))
      return context.Json(403, {{"message", "Upload exchanges require an encrypted host session."}});
    const auto body = context.ParseEncryptedBody(request, &host, "training-uploads/exchange");
    naim::controller::TrainingUploads uploads(context.store(), db_path);
    return context.EncryptedResponse(&host, "training-uploads/exchange", uploads.Exchange(host.node_name, body));
  } catch (const json::exception&) {
    return support_.build_json_response(422, {{"message", "Complete the required upload exchange fields."}}, {});
  } catch (const std::out_of_range&) {
    return support_.build_json_response(404, {{"message", "Upload not found for this node."}}, {});
  } catch (const std::invalid_argument& error) {
    return support_.build_json_response(422, {{"message", error.what()}}, {});
  } catch (const std::logic_error& error) {
    return support_.build_json_response(409, {{"message", error.what()}}, {});
  } catch (const std::exception& error) {
    return support_.build_json_response(500, {{"message", error.what()}}, {});
  }
}

HttpResponse HostdHttpService::HandleControllerCheckExchange(
    const std::string &db_path, const HttpRequest &request) const {
  if (request.method != "POST")
    return support_.build_json_response(405, {{"message", "Use POST for a controller input exchange."}}, {});
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated || !json::parse(request.body).value("encrypted", false))
      return context.Json(403, {{"message", "Use an encrypted worker session."}});
    auto host = *authenticated;
    const auto body = context.ParseEncryptedBody(request, &host, "controller-checks/exchange");
    const auto result = naim::controller::TrainingControllerChecks(db_path, "")
                            .WorkerInputs(host.node_name, body.at("assignment_id"), body);
    context.store().RenewHostAssignmentLease(body.at("assignment_id"));
    return context.EncryptedResponse(&host, "controller-checks/exchange", result);
  } catch (const std::exception &error) {
    return support_.build_json_response(409, {{"message", error.what()}}, {});
  }
}

HttpResponse HostdHttpService::HandleTrainingBudgetExchange(
    const std::string &db_path, const HttpRequest &request) const {
  if (request.method != "POST")
    return support_.build_json_response(
        405, {{"message", "Use POST for a GPU lease exchange."}}, {});
  try {
    HostdRequestContext context(support_, db_path);
    const auto authenticated = context.Authenticate(request);
    if (!authenticated)
      return context.Json(403,
                          {{"message", "Invalid or missing worker session."}});
    auto host = *authenticated;
    if (!json::parse(request.body).value("encrypted", false))
      return context.Json(
          403, {{"message", "GPU leases require an encrypted host session."}});
    const auto body =
        context.ParseEncryptedBody(request, &host, "training-budget/exchange");
    const auto assignment_id = body.at("assignment_id").get<int>();
    const auto assignment = context.store().LoadHostAssignment(assignment_id);
    if (!assignment || assignment->node_name != host.node_name ||
        assignment->assignment_type != "model-training-run")
      return context.Json(
          404, {{"message", "Training assignment not found for this node."}});
    const auto payload = json::parse(assignment->desired_state_json);
    const auto config = payload.at("training_config");
    const auto lease_id = body.at("lease_id").get<std::string>();
    if (config.value("gpu_lease_id", std::string{}) != lease_id)
      return context.Json(
          404, {{"message", "GPU lease not found for this assignment."}});
    if (config.contains("controller_budget_source")) {
      const auto result = naim::controller::TrainingControllerChecks(db_path, "")
                              .WorkerBudget(host.node_name, assignment_id, body);
      return context.EncryptedResponse(&host, "training-budget/exchange", result);
    }
    naim::controller::TrainingBudgetLedger ledger(db_path);
    const auto lease = ledger.Lease(lease_id);
    if (lease.at("node_name") != host.node_name ||
        lease.at("job_id") != payload.at("job_id") ||
        lease.at("gpu_count") != config.at("gpu_ids").size() ||
        lease.at("budget_id") != config.at("experiment_budget_id"))
      return context.Json(
          409,
          {{"message", "The GPU lease does not match the assigned work."}});
    const auto action = body.at("action").get<std::string>();
    json result;
    if (action == "activate") {
      if (assignment->status != naim::HostAssignmentStatus::Claimed)
        return context.Json(
            409, {{"message", "Claim the assignment before GPU allocation."}});
      result = ledger.Activate(lease_id, assignment_id, host.node_name);
    } else if (action == "release_unstarted") {
      if (!body.at("gpu_ms").is_number_integer() || body.at("gpu_ms") != 0)
        throw std::invalid_argument(
            "An unstarted GPU receipt must report zero use.");
      result = ledger.ReleaseUnstarted(lease_id, assignment_id, host.node_name,
                                       body.at("receipt_id"));
    } else if (action == "observe" || action == "settle") {
      if (!body.at("gpu_ms").is_number_integer())
        throw std::invalid_argument(
            "Send GPU allocation time as integer milliseconds.");
      result = action == "observe"
                   ? ledger.Observe(lease_id, assignment_id, body.at("gpu_ms"))
                   : ledger.Settle(lease_id, assignment_id, body.at("gpu_ms"),
                                   body.at("receipt_id"));
    } else {
      throw std::invalid_argument(
          "Use activate, observe, settle, or release_unstarted for a GPU lease.");
    }
    return context.EncryptedResponse(&host, "training-budget/exchange",
                                     {{"lease", result}});
  } catch (const naim::controller::TrainingBudgetConflict &error) {
    return support_.build_json_response(409, {{"message", error.what()}}, {});
  } catch (const json::exception &) {
    return support_.build_json_response(
        422, {{"message", "Complete the GPU lease exchange fields."}}, {});
  } catch (const std::out_of_range &) {
    return support_.build_json_response(
        404, {{"message", "Training GPU lease not found."}}, {});
  } catch (const std::invalid_argument &error) {
    return support_.build_json_response(422, {{"message", error.what()}}, {});
  } catch (const std::logic_error &error) {
    return support_.build_json_response(409, {{"message", error.what()}}, {});
  } catch (const std::exception &error) {
    return support_.build_json_response(500, {{"message", error.what()}}, {});
  }
}
