#include "naim/control/host/host_registry_service.h"

#include <filesystem>
#include <fstream>
#include <cctype>
#include <cstdint>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <stdexcept>
#include <utility>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/security/crypto_utils.h"
#include "naim/runtime/runtime_status.h"

namespace naim::controller {

namespace {

using nlohmann::json;

constexpr int kPeerLinkFreshSeconds = 120;
constexpr std::string_view kHostdReleasePlaneName = "system:hostd-release";
constexpr std::string_view kHostdSelfUpdateAssignmentType = "hostd-self-update";
constexpr std::string_view kKnowledgeVaultApplyAssignmentType = "knowledge-vault-apply";

struct HostInventorySummary {
  std::string storage_root;
  int gpu_count = 0;
  std::uint64_t total_memory_bytes = 0;
  std::uint64_t storage_total_bytes = 0;
  std::uint64_t storage_free_bytes = 0;
  bool has_storage_capacity = false;
};

std::string TrimWhitespace(const std::string& value) {
  std::size_t start = 0;
  while (start < value.size() &&
         std::isspace(static_cast<unsigned char>(value[start])) != 0) {
    ++start;
  }

  std::size_t end = value.size();
  while (end > start &&
         std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }

  return value.substr(start, end - start);
}

json ParseCapabilitiesJson(const std::string& capabilities_json) {
  if (capabilities_json.empty()) {
    return json::object();
  }
  return json::parse(capabilities_json, nullptr, false).is_discarded()
             ? json::object()
             : json::parse(capabilities_json, nullptr, false);
}

json BuildTransportCapabilities(const naim::RegisteredHostRecord& host) {
  const json capabilities = ParseCapabilitiesJson(host.capabilities_json);
  const json transport =
      capabilities.contains("transport") && capabilities.at("transport").is_object()
          ? capabilities.at("transport")
          : json::object();
  return json{
      {"preferred_control_transport",
       transport.value(
           "preferred_control_transport",
           host.transport_mode == "out" ? std::string("http-long-poll")
                                        : host.transport_mode)},
      {"supported_control_transports",
       transport.contains("supported_control_transports") &&
               transport.at("supported_control_transports").is_array()
           ? transport.at("supported_control_transports")
           : json::array({"http-long-poll"})},
      {"supports_keep_alive", transport.value("supports_keep_alive", false)},
      {"supports_long_poll", transport.value("supports_long_poll", false)},
      {"supports_resumable_transfer",
       transport.value("supports_resumable_transfer", false)},
  };
}

HostInventorySummary BuildInventorySummary(
    const naim::RegisteredHostRecord& host,
    const std::optional<naim::HostObservation>& observation) {
  HostInventorySummary summary;
  const json capabilities = ParseCapabilitiesJson(host.capabilities_json);
  if (capabilities.contains("storage_root") && capabilities["storage_root"].is_string()) {
    summary.storage_root = capabilities["storage_root"].get<std::string>();
  }
  if (observation.has_value()) {
    if (!observation->gpu_telemetry_json.empty()) {
      summary.gpu_count = static_cast<int>(
          naim::DeserializeGpuTelemetryJson(observation->gpu_telemetry_json).devices.size());
    }
    if (!observation->cpu_telemetry_json.empty()) {
      summary.total_memory_bytes =
          naim::DeserializeCpuTelemetryJson(observation->cpu_telemetry_json).total_memory_bytes;
    }
    if (!observation->disk_telemetry_json.empty()) {
      const auto disk = naim::DeserializeDiskTelemetryJson(observation->disk_telemetry_json);
      // The authenticated current inventory overrides the initial registration path.
      for (const auto& item : disk.items) {
        if (item.disk_name == "storage-root" && !item.mount_point.empty()) {
          summary.storage_root = item.mount_point;
          break;
        }
      }
      for (const auto& item : disk.items) {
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

bool IsStorageRoleEligible(
    const HostInventorySummary& inventory,
    const std::string& derived_role) {
  return !inventory.storage_root.empty() &&
         inventory.storage_total_bytes > kStorageRoleMinDiskBytes &&
         (derived_role == "storage" || derived_role == "worker");
}

json LoadReleaseManifest(const std::string& manifest_path) {
  std::ifstream input(manifest_path);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open release manifest '" + manifest_path + "'");
  }
  const json manifest = json::parse(input, nullptr, true, true);
  if (!manifest.is_object()) {
    throw std::runtime_error("release manifest must be a JSON object");
  }
  if (!manifest.contains("tag") || !manifest.at("tag").is_string()) {
    throw std::runtime_error("release manifest is missing string field 'tag'");
  }
  if (!manifest.contains("images") || !manifest.at("images").is_object()) {
    throw std::runtime_error("release manifest is missing object field 'images'");
  }
  const auto& images = manifest.at("images");
  if (!images.contains("hostd") || !images.at("hostd").is_string()) {
    throw std::runtime_error("release manifest is missing string field 'images.hostd'");
  }
  return manifest;
}

json ParseAssignmentJsonObject(const std::string& serialized) {
  if (serialized.empty()) {
    return json::object();
  }
  const auto parsed = json::parse(serialized, nullptr, false);
  return parsed.is_object() ? parsed : json::object();
}

}  // namespace

HostRegistryService::HostRegistryService(
    std::string db_path,
    HostRegistryEventSink event_sink)
    : db_path_(std::move(db_path)), event_sink_(std::move(event_sink)) {}

json HostRegistryService::BuildPayload(
    const std::optional<std::string>& node_name) const {
  naim::ControllerStore store(db_path_);
  store.Initialize();
  const auto observations = store.LoadHostObservations(node_name);
  store.DeleteStaleHostPeerLinks(
      ControllerTimeSupport::SqlTimestampAfterSeconds(-kPeerLinkFreshSeconds));
  const auto all_peer_links = store.LoadHostPeerLinks();
  const auto all_registered_hosts = store.LoadRegisteredHosts(std::nullopt);
  std::set<std::string> registered_node_names;
  for (const auto& registered_host : all_registered_hosts) {
    registered_node_names.insert(registered_host.node_name);
  }
  std::map<std::string, std::vector<naim::HostPeerLinkRecord>> peer_links_by_node;
  for (const auto& link : all_peer_links) {
    peer_links_by_node[link.observer_node_name].push_back(link);
  }
  std::map<std::string, naim::HostObservation> observation_by_node;
  for (const auto& observation : observations) {
    observation_by_node[observation.node_name] = observation;
  }

  json items = json::array();
  for (const auto& host : store.LoadRegisteredHosts(node_name)) {
    const auto observation_it = observation_by_node.find(host.node_name);
    const std::optional<naim::HostObservation> observation =
        observation_it == observation_by_node.end()
            ? std::nullopt
            : std::optional<naim::HostObservation>(observation_it->second);
    const auto inventory = BuildInventorySummary(host, observation);
    const auto [derived_role, role_reason] =
        host.derived_role.empty() ? DeriveRole(inventory)
                                  : std::pair<std::string, std::string>(
                                        host.derived_role,
                                        host.role_reason.empty() ? DeriveRole(inventory).second
                                                                 : host.role_reason);
    std::set<std::string> plane_participation;
    if (observation.has_value() && !observation->plane_name.empty()) {
      plane_participation.insert(observation->plane_name);
    }
    json planes = json::array();
    for (const auto& plane_name_value : plane_participation) {
      planes.push_back(plane_name_value);
    }
    json lan_peers = json::array();
    json unregistered_lan_peers = json::array();
    if (const auto peer_it = peer_links_by_node.find(host.node_name);
        peer_it != peer_links_by_node.end()) {
      for (const auto& link : peer_it->second) {
        json peer_payload{
            {"peer_node_name", link.peer_node_name},
            {"peer_endpoint", link.peer_endpoint.empty() ? json(nullptr) : json(link.peer_endpoint)},
            {"local_interface",
             link.local_interface.empty() ? json(nullptr) : json(link.local_interface)},
            {"remote_address",
             link.remote_address.empty() ? json(nullptr) : json(link.remote_address)},
            {"seen_udp", link.seen_udp},
            {"tcp_reachable", link.tcp_reachable},
            {"rtt_ms", link.rtt_ms > 0 ? json(link.rtt_ms) : json(nullptr)},
            {"last_seen_at", link.last_seen_at.empty() ? json(nullptr) : json(link.last_seen_at)},
            {"last_probe_at", link.last_probe_at.empty() ? json(nullptr) : json(link.last_probe_at)},
        };
        if (registered_node_names.empty() ||
            registered_node_names.count(link.peer_node_name) > 0) {
          lan_peers.push_back(std::move(peer_payload));
        } else {
          peer_payload["diagnostic_reason"] = "unregistered_node";
          unregistered_lan_peers.push_back(std::move(peer_payload));
        }
      }
    }
    // The address that the plane links of other hosts use (hostd heartbeat).
    const json capabilities = json::parse(host.capabilities_json, nullptr, false);
    const json link_address =
        capabilities.is_object() && capabilities.contains("link_address") &&
                capabilities.at("link_address").is_string()
            ? capabilities.at("link_address")
            : json(nullptr);
    items.push_back(json{
        {"node_name", host.node_name},
        {"advertised_address",
         host.advertised_address.empty() ? json(nullptr) : json(host.advertised_address)},
        {"link_address", link_address},
        {"transport_mode", host.transport_mode},
        {"transport_capabilities", BuildTransportCapabilities(host)},
        {"execution_mode",
         host.execution_mode.empty() ? json("mixed") : json(host.execution_mode)},
        {"registration_state", host.registration_state},
        {"onboarding_state",
         host.onboarding_state.empty() ? json("none") : json(host.onboarding_state)},
        {"session_state", host.session_state},
        {"derived_role", derived_role},
        {"role_eligible", derived_role == "storage" || derived_role == "worker"},
        {"storage_role_enabled", host.storage_role_enabled},
        {"pool", host.pool.empty() ? json(nullptr) : json(host.pool)},
        {"storage_role_eligible",
         IsStorageRoleEligible(inventory, derived_role)},
        {"role_reason", role_reason.empty() ? json(nullptr) : json(role_reason)},
        {"last_inventory_scan_at",
         host.last_inventory_scan_at.empty() ? json(nullptr) : json(host.last_inventory_scan_at)},
        {"controller_public_key_fingerprint",
         host.controller_public_key_fingerprint.empty()
             ? json(nullptr)
             : json(host.controller_public_key_fingerprint)},
        {"host_public_key_fingerprint",
         host.public_key_base64.empty()
             ? json(nullptr)
             : json(naim::ComputeKeyFingerprintHex(host.public_key_base64))},
        {"status_message",
         host.status_message.empty() ? json(nullptr) : json(host.status_message)},
        {"last_session_at",
         host.last_session_at.empty() ? json(nullptr) : json(host.last_session_at)},
        {"session_expires_at",
         host.session_expires_at.empty() ? json(nullptr) : json(host.session_expires_at)},
        {"last_heartbeat_at",
         host.last_heartbeat_at.empty() ? json(nullptr) : json(host.last_heartbeat_at)},
        {"capacity_summary",
         json{
             {"storage_root",
              inventory.storage_root.empty() ? json(nullptr) : json(inventory.storage_root)},
             {"storage_total_bytes", inventory.has_storage_capacity
                                         ? json(inventory.storage_total_bytes)
                                         : json(nullptr)},
             {"storage_free_bytes", inventory.has_storage_capacity
                                        ? json(inventory.storage_free_bytes)
                                        : json(nullptr)},
             {"gpu_count", inventory.gpu_count},
             {"total_memory_bytes", inventory.total_memory_bytes > 0
                                        ? json(inventory.total_memory_bytes)
                                        : json(nullptr)},
        }},
        {"plane_participation", planes},
        {"lan_peers", std::move(lan_peers)},
        {"unregistered_lan_peers", std::move(unregistered_lan_peers)},
        {"updated_at", host.updated_at},
    });
  }

  return json{
      {"service", "naim-controller"},
      {"db_path", db_path_},
      {"node_name", node_name.has_value() ? json(*node_name) : json(nullptr)},
      {"items", items},
  };
}

int HostRegistryService::ShowHosts(const std::optional<std::string>& node_name) const {
  std::cout << BuildPayload(node_name).dump(2) << "\n";
  return 0;
}

json HostRegistryService::ProvisionHostPayload(const std::string& node_name) const {
  if (node_name.empty()) {
    throw std::invalid_argument("missing required field 'node_name'");
  }
  naim::ControllerStore store(db_path_);
  store.Initialize();
  if (store.LoadRegisteredHost(node_name).has_value()) {
    throw std::invalid_argument("host node already exists");
  }
  const std::string onboarding_key = naim::RandomTokenBase64(24);
  naim::RegisteredHostRecord host;
  host.node_name = node_name;
  host.transport_mode = "out";
  host.execution_mode = "mixed";
  host.registration_state = "provisioned";
  host.onboarding_key_hash = naim::ComputeSha256Hex(onboarding_key);
  host.onboarding_state = "pending";
  host.derived_role = "ineligible";
  host.role_reason = "awaiting first inventory scan";
  host.session_state = "disconnected";
  host.status_message = "node provisioned; awaiting naim-node onboarding";
  store.UpsertRegisteredHost(host);
  event_sink_(store, "provisioned", "provisioned host node for onboarding",
              json::object(), node_name, "info");
  return json{{"service", "naim-controller"},
              {"node_name", node_name},
              {"onboarding_key", onboarding_key},
              {"onboarding_state", host.onboarding_state}};
}

int HostRegistryService::ProvisionHost(const std::string& node_name) const {
  std::cout << ProvisionHostPayload(node_name).dump(2) << "\n";
  return 0;
}

int HostRegistryService::RevokeHost(
    const std::string& node_name,
    const std::optional<std::string>& status_message) const {
  naim::ControllerStore store(db_path_);
  store.Initialize();

  auto host = store.LoadRegisteredHost(node_name);
  if (!host.has_value()) {
    throw std::runtime_error("registered host '" + node_name + "' not found");
  }

  const std::string previous_state = host->registration_state;
  host->registration_state = "revoked";
  host->session_state = "revoked";
  host->session_token.clear();
  host->session_expires_at.clear();
  host->session_host_sequence = 0;
  host->session_controller_sequence = 0;
  host->status_message = status_message.value_or("revoked by operator");
  store.UpsertRegisteredHost(*host);
  event_sink_(
      store,
      "revoked",
      host->status_message,
      json{{"previous_registration_state", previous_state}},
      node_name,
      "warning");

  std::cout << "host revoked: " << node_name
            << " previous_registration_state=" << previous_state << "\n";
  return 0;
}

int HostRegistryService::RotateHostKey(
    const std::string& node_name,
    const std::string& public_key_base64,
    const std::optional<std::string>& status_message) const {
  naim::ControllerStore store(db_path_);
  store.Initialize();

  auto host = store.LoadRegisteredHost(node_name);
  if (!host.has_value()) {
    throw std::runtime_error("registered host '" + node_name + "' not found");
  }

  const std::string previous_fingerprint =
      host->public_key_base64.empty()
          ? std::string{}
          : naim::ComputeKeyFingerprintHex(host->public_key_base64);
  host->public_key_base64 = TrimWhitespace(public_key_base64);
  host->registration_state = "registered";
  host->session_state = "rotation-pending";
  host->session_token.clear();
  host->session_expires_at.clear();
  host->session_host_sequence = 0;
  host->session_controller_sequence = 0;
  host->status_message = status_message.value_or("host public key rotated by operator");
  store.UpsertRegisteredHost(*host);
  event_sink_(
      store,
      "rotated-key",
      host->status_message,
      json{
          {"previous_fingerprint",
           previous_fingerprint.empty() ? json(nullptr) : json(previous_fingerprint)},
          {"next_fingerprint", naim::ComputeKeyFingerprintHex(host->public_key_base64)},
      },
      node_name,
      "info");

  std::cout << "host key rotated: " << node_name
            << " fingerprint=" << naim::ComputeKeyFingerprintHex(host->public_key_base64)
            << "\n";
  return 0;
}

nlohmann::json HostRegistryService::ResetHostOnboardingPayload(
    const std::string& node_name,
    const std::optional<std::string>& status_message) const {
  naim::ControllerStore store(db_path_);
  store.Initialize();

  auto host = store.LoadRegisteredHost(node_name);
  if (!host.has_value()) {
    throw std::runtime_error("registered host '" + node_name + "' not found");
  }
  if (host->session_state == "connected") {
    throw std::runtime_error(
        "registered host '" + node_name +
        "' is connected; stop hostd or revoke the host before resetting onboarding");
  }

  const auto pending_assignments =
      store.LoadHostAssignments(node_name, naim::HostAssignmentStatus::Pending);
  const auto claimed_assignments =
      store.LoadHostAssignments(node_name, naim::HostAssignmentStatus::Claimed);
  if (!pending_assignments.empty() || !claimed_assignments.empty()) {
    throw std::runtime_error(
        "registered host '" + node_name +
        "' has pending or claimed assignments; drain or finish assignments before resetting");
  }

  const std::string previous_registration_state = host->registration_state;
  const std::string previous_onboarding_state = host->onboarding_state;
  const std::string previous_session_state = host->session_state;
  const std::string previous_fingerprint =
      host->public_key_base64.empty()
          ? std::string{}
          : naim::ComputeKeyFingerprintHex(host->public_key_base64);

  const std::string onboarding_key = naim::RandomTokenBase64(24);
  host->public_key_base64.clear();
  host->controller_public_key_fingerprint.clear();
  host->registration_state = "provisioned";
  host->onboarding_key_hash = naim::ComputeSha256Hex(onboarding_key);
  host->onboarding_state = "pending";
  host->derived_role = "ineligible";
  host->role_reason = "awaiting first inventory scan";
  host->storage_role_enabled = false;
  host->last_inventory_scan_at.clear();
  host->session_state = "disconnected";
  host->session_token.clear();
  host->session_expires_at.clear();
  host->session_host_sequence = 0;
  host->session_controller_sequence = 0;
  host->capabilities_json = "{}";
  host->status_message =
      status_message.value_or("host onboarding reset by operator");
  host->last_session_at.clear();
  host->last_heartbeat_at.clear();
  store.UpsertRegisteredHost(*host);

  event_sink_(
      store,
      "reset-onboarding",
      host->status_message,
      json{
          {"previous_registration_state", previous_registration_state},
          {"previous_onboarding_state", previous_onboarding_state},
          {"previous_session_state", previous_session_state},
          {"previous_fingerprint",
           previous_fingerprint.empty() ? json(nullptr) : json(previous_fingerprint)},
      },
      node_name,
      "warning");

  return json{
      {"service", "naim-controller"},
      {"node_name", node_name},
      {"registration_state", host->registration_state},
      {"onboarding_state", host->onboarding_state},
      {"onboarding_key", onboarding_key},
      {"status_message", host->status_message},
  };
}

int HostRegistryService::ResetHostOnboarding(
    const std::string& node_name,
    const std::optional<std::string>& status_message) const {
  std::cout << ResetHostOnboardingPayload(node_name, status_message).dump(2) << "\n";
  return 0;
}

nlohmann::json HostRegistryService::SetHostStorageRolePayload(
    const std::string& node_name,
    bool enabled,
    const std::optional<std::string>& status_message) const {
  naim::ControllerStore store(db_path_);
  store.Initialize();

  auto host = store.LoadRegisteredHost(node_name);
  if (!host.has_value()) {
    throw std::runtime_error("registered host '" + node_name + "' not found");
  }

  const auto observations = store.LoadHostObservations(node_name);
  const std::optional<naim::HostObservation> observation =
      observations.empty()
          ? std::nullopt
          : std::optional<naim::HostObservation>(observations.front());
  const auto inventory = BuildInventorySummary(*host, observation);
  const std::string derived_role =
      host->derived_role.empty() ? DeriveRole(inventory).first : host->derived_role;
  if (enabled && !IsStorageRoleEligible(inventory, derived_role)) {
    throw std::runtime_error(
        "registered host '" + node_name +
        "' is not eligible for storage role");
  }

  const bool previous_enabled = host->storage_role_enabled;
  host->storage_role_enabled = enabled;
  host->status_message =
      status_message.value_or(enabled ? "storage role enabled by operator"
                                      : "storage role disabled by operator");
  store.UpsertRegisteredHost(*host);

  event_sink_(
      store,
      "storage-role-updated",
      host->status_message,
      json{
          {"previous_enabled", previous_enabled},
          {"enabled", enabled},
          {"storage_root",
           inventory.storage_root.empty() ? json(nullptr) : json(inventory.storage_root)},
          {"storage_total_bytes", inventory.has_storage_capacity
                                      ? json(inventory.storage_total_bytes)
                                      : json(nullptr)},
          {"storage_free_bytes", inventory.has_storage_capacity
                                     ? json(inventory.storage_free_bytes)
                                     : json(nullptr)},
      },
      node_name,
      "info");

  return json{
      {"service", "naim-controller"},
      {"node_name", node_name},
      {"storage_role_enabled", host->storage_role_enabled},
      {"storage_root",
       inventory.storage_root.empty() ? json(nullptr) : json(inventory.storage_root)},
      {"status_message", host->status_message},
  };
}

int HostRegistryService::SetHostStorageRole(
    const std::string& node_name,
    bool enabled,
    const std::optional<std::string>& status_message) const {
  std::cout << SetHostStorageRolePayload(node_name, enabled, status_message).dump(2) << "\n";
  return 0;
}

nlohmann::json HostRegistryService::SetHostPoolPayload(const std::string& node_name,
                                                       const std::string& pool) const {
  static const std::regex kPoolPattern("^[a-z0-9][a-z0-9-]{0,62}$");
  if (!pool.empty() && !std::regex_match(pool, kPoolPattern)) {
    throw std::invalid_argument(
        "pool must be 1 to 63 characters: lowercase letters, digits and '-', "
        "and must start with a letter or a digit");
  }
  naim::ControllerStore store(db_path_);
  store.Initialize();
  const auto host = store.LoadRegisteredHost(node_name);
  if (!host.has_value()) {
    throw std::out_of_range("registered host '" + node_name + "' not found");
  }
  if (!store.UpdateRegisteredHostPool(node_name, pool)) {
    throw std::out_of_range("registered host '" + node_name + "' not found");
  }
  event_sink_(
      store,
      "pool-updated",
      pool.empty() ? "node pool removed by operator" : "node pool set by operator",
      json{{"previous_pool", host->pool.empty() ? json(nullptr) : json(host->pool)},
           {"pool", pool.empty() ? json(nullptr) : json(pool)}},
      node_name,
      "info");
  return json{{"service", "naim-controller"},
              {"node_name", node_name},
              {"pool", pool.empty() ? json(nullptr) : json(pool)}};
}

nlohmann::json HostRegistryService::StartManagedReleaseRolloutPayload(
    const std::string& manifest_path,
    const std::optional<std::string>& status_message) const {
  const json manifest = LoadReleaseManifest(manifest_path);
  const std::string release_tag = manifest.at("tag").get<std::string>();
  const std::string hostd_image = manifest.at("images").at("hostd").get<std::string>();
  const auto knowledge_image_it = manifest.at("images").find("knowledge-runtime");
  const std::optional<std::string> knowledge_image =
      (knowledge_image_it != manifest.at("images").end() && knowledge_image_it->is_string())
          ? std::make_optional(knowledge_image_it->get<std::string>())
          : std::nullopt;
  const std::string now = ControllerTimeSupport::UtcNowSqlTimestamp();

  naim::ControllerStore store(db_path_);
  store.Initialize();

  // Each GPU backend has its own hostd build. images.hostd is the build of the
  // release backend (manifest gpu_backend, default cuda). A host that reports
  // another backend gets images.hostd-<backend>, or no update when the release
  // has no such build. An older hostd reports no backend field; its telemetry
  // source tells the backend. A host without GPU telemetry runs the release
  // build and keeps it.
  const std::string release_backend = manifest.value("gpu_backend", std::string("cuda"));
  std::map<std::string, std::string> host_backends;
  for (const auto& observation : store.LoadHostObservations()) {
    if (observation.gpu_telemetry_json.empty()) {
      continue;
    }
    try {
      const auto backend =
          naim::DeserializeGpuTelemetryJson(observation.gpu_telemetry_json).ReportedBackend();
      if (!backend.empty()) {
        host_backends[observation.node_name] = backend;
      }
    } catch (const std::exception&) {
      // Unreadable telemetry: the host keeps the release backend below.
    }
  }

  std::vector<naim::HostAssignment> assignments;
  json targeted_nodes = json::array();
  json skipped_nodes = json::array();
  json knowledge_vault_services = json::array();
  for (const auto& host : store.LoadRegisteredHosts(std::nullopt)) {
    if (host.registration_state != "registered" || host.session_state != "connected") {
      continue;
    }
    const auto backend_it = host_backends.find(host.node_name);
    const std::string backend =
        backend_it == host_backends.end() ? release_backend : backend_it->second;
    std::string host_image = hostd_image;
    if (backend != release_backend) {
      const auto image_it = manifest.at("images").find("hostd-" + backend);
      if (image_it == manifest.at("images").end() || !image_it->is_string()) {
        skipped_nodes.push_back(json{{"node_name", host.node_name}, {"gpu_backend", backend}});
        continue;
      }
      host_image = image_it->get<std::string>();
    }
    naim::HostAssignment assignment;
    assignment.node_name = host.node_name;
    assignment.plane_name = std::string(kHostdReleasePlaneName);
    assignment.desired_generation = 0;
    assignment.max_attempts = 3;
    assignment.assignment_type = std::string(kHostdSelfUpdateAssignmentType);
    assignment.desired_state_json = json{
        {"release_tag", release_tag},
        {"hostd_image", host_image},
        {"notify_at", now},
        {"source_manifest_path", manifest_path},
    }.dump();
    assignment.status = naim::HostAssignmentStatus::Pending;
    assignment.status_message = "queued hostd self-update for release " + release_tag;
    assignments.push_back(std::move(assignment));
    targeted_nodes.push_back(host.node_name);
  }

  if (knowledge_image.has_value()) {
    KnowledgeVaultServiceRepository repository;
    for (auto record : repository.LoadServices(db_path_)) {
      if (record.node_name.empty()) {
        continue;
      }
      const auto host = store.LoadRegisteredHost(record.node_name);
      if (!host.has_value() || host->registration_state != "registered" ||
          host->session_state != "connected") {
        continue;
      }

      auto desired_state = ParseAssignmentJsonObject(record.desired_state_json);
      desired_state["service_id"] = record.service_id;
      desired_state["node_name"] = record.node_name;
      desired_state["image"] = *knowledge_image;
      desired_state["endpoint_host"] = record.endpoint_host;
      desired_state["endpoint_port"] = record.endpoint_port;
      desired_state["release_tag"] = release_tag;
      desired_state["source_manifest_path"] = manifest_path;

      record.image = *knowledge_image;
      record.desired_state_json = desired_state.dump();
      record.status = "starting";
      record.status_message = "queued knowledge vault refresh for release " + release_tag;
      repository.UpsertService(db_path_, record);

      naim::HostAssignment assignment;
      assignment.node_name = record.node_name;
      assignment.plane_name = "knowledge-vault:" + record.service_id;
      assignment.desired_generation = 0;
      assignment.max_attempts = 3;
      assignment.assignment_type = std::string(kKnowledgeVaultApplyAssignmentType);
      assignment.desired_state_json = record.desired_state_json;
      assignment.status = naim::HostAssignmentStatus::Pending;
      assignment.status_message = "queued knowledge vault refresh for release " + release_tag;
      assignments.push_back(std::move(assignment));

      knowledge_vault_services.push_back(json{
          {"service_id", record.service_id},
          {"node_name", record.node_name},
          {"image", record.image},
      });
    }
  }

  if (!assignments.empty()) {
    store.EnqueueHostAssignments(
        assignments,
        "superseded by managed release rollout " + release_tag);
  }
  store.AppendEvent(naim::EventRecord{
      0,
      std::string(kHostdReleasePlaneName),
      "",
      "",
      std::nullopt,
      std::nullopt,
      "release",
      "managed-release-rollout-enqueued",
      "info",
      status_message.value_or("controller queued managed release rollout for " + release_tag),
      json{
          {"release_tag", release_tag},
          {"hostd_image", hostd_image},
          {"targeted_nodes", targeted_nodes},
          {"skipped_nodes", skipped_nodes},
          {"knowledge_vault_services", knowledge_vault_services},
      }.dump(),
      "",
  });

  json result{
      {"service", "naim-controller"},
      {"release_tag", release_tag},
      {"hostd_image", hostd_image},
      {"notify_at", now},
      {"targeted_nodes", targeted_nodes},
      {"targeted_count", targeted_nodes.size()},
      {"skipped_nodes", skipped_nodes},
      {"managed_assignment_count", assignments.size()},
      {"knowledge_vault_services", knowledge_vault_services},
      {"knowledge_vault_apply_count", knowledge_vault_services.size()},
  };
  if (knowledge_image.has_value()) {
    result["knowledge_runtime_image"] = *knowledge_image;
  }
  return result;
}

int HostRegistryService::StartManagedReleaseRollout(
    const std::string& manifest_path,
    const std::optional<std::string>& status_message) const {
  std::cout << StartManagedReleaseRolloutPayload(manifest_path, status_message).dump(2) << "\n";
  return 0;
}

}  // namespace naim::controller
