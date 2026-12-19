#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/host/host_registry_service.h"
#include "naim/control/host/managed_release_rollout.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"

namespace fs = std::filesystem;
using naim::controller::ManagedReleaseRollout;
using nlohmann::json;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string MakeTempDbPath(const std::string& test_name) {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root =
    fs::temp_directory_path() / ("naim-host-registry-tests-" + std::to_string(suffix)) / test_name;
  std::error_code error;
  fs::remove_all(root, error);
  fs::create_directories(root);
  return (root / "controller.sqlite").string();
}

void SeedHost(
    naim::ControllerStore& store,
    const std::string& node_name,
    const std::string& storage_root) {
  naim::RegisteredHostRecord host;
  host.node_name = node_name;
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "connected";
  host.session_expires_at = naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(600);
  host.last_heartbeat_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  host.transport_mode = "out";
  host.execution_mode = "mixed";
  host.capabilities_json = json{{"storage_root", storage_root}}.dump();
  store.UpsertRegisteredHost(host);
}

naim::controller::HostRegistryEventSink TestEventSink() {
  return [](naim::ControllerStore& store,
            const std::string& event_type,
            const std::string& message,
            const json& payload,
            const std::string& node_name,
            const std::string& severity) {
    store.AppendEvent(naim::EventRecord{
        0,
        "",
        node_name,
        "",
        std::nullopt,
        std::nullopt,
        "host-registry",
        event_type,
        severity,
        message,
        payload.dump(),
        "",
    });
  };
}

void SeedObservation(
    naim::ControllerStore& store,
    const std::string& node_name,
    const std::string& storage_root,
    int gpu_count,
    std::uint64_t total_memory_bytes,
    std::uint64_t storage_total_bytes,
    std::uint64_t storage_free_bytes,
    int gpu_total_vram_mb = 24576) {
  naim::HostObservation observation;
  observation.node_name = node_name;
  observation.status = naim::HostObservationStatus::Idle;
  observation.heartbeat_at = "2026-04-09 11:30:00";

  naim::GpuTelemetrySnapshot gpu;
  gpu.source = "test";
  gpu.collected_at = observation.heartbeat_at;
  for (int index = 0; index < gpu_count; ++index) {
    gpu.devices.push_back(naim::GpuDeviceTelemetry{
        std::to_string(index),
        gpu_total_vram_mb,
        0,
        gpu_total_vram_mb,
        0,
        0,
        false,
        {},
    });
  }
  observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(gpu);

  naim::CpuTelemetrySnapshot cpu;
  cpu.source = "test";
  cpu.collected_at = observation.heartbeat_at;
  cpu.total_memory_bytes = total_memory_bytes;
  cpu.available_memory_bytes = total_memory_bytes;
  cpu.used_memory_bytes = 0;
  observation.cpu_telemetry_json = naim::SerializeCpuTelemetryJson(cpu);

  naim::DiskTelemetrySnapshot disk;
  disk.source = "test";
  disk.collected_at = observation.heartbeat_at;
  naim::DiskTelemetryRecord record;
  record.disk_name = "storage-root";
  record.node_name = node_name;
  record.mount_point = storage_root;
  record.total_bytes = storage_total_bytes;
  record.free_bytes = storage_free_bytes;
  record.used_bytes = storage_total_bytes > storage_free_bytes
                          ? storage_total_bytes - storage_free_bytes
                          : 0;
  disk.items.push_back(record);
  observation.disk_telemetry_json = naim::SerializeDiskTelemetryJson(disk);

  store.UpsertHostObservation(observation);
}

json LoadSingleHostPayload(
    const std::string& test_name,
    int gpu_count,
    std::uint64_t total_memory_bytes,
    std::uint64_t storage_total_bytes,
    int gpu_total_vram_mb = 24576) {
  const std::string db_path = MakeTempDbPath(test_name);
  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHost(store, test_name, "/srv/" + test_name);
  SeedObservation(
      store,
      test_name,
      "/srv/" + test_name,
      gpu_count,
      total_memory_bytes,
      storage_total_bytes,
      storage_total_bytes / 2,
      gpu_total_vram_mb);

  const naim::controller::HostRegistryService service(
      db_path,
      [](naim::ControllerStore&,
         const std::string&,
         const std::string&,
         const json&,
         const std::string&,
         const std::string&) {});
  const json payload = service.BuildPayload(test_name);
  Expect(payload.at("items").size() == 1, "expected one host registry item");
  return payload.at("items").at(0);
}

void TestDerivesStorageRole() {
  constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
  const json item = LoadSingleHostPayload(
      "storage-node",
      0,
      128ULL * kGiB,
      200ULL * kGiB);
  Expect(item.at("derived_role").get<std::string>() == "storage", "expected storage role");
  Expect(item.at("role_eligible").get<bool>(), "storage role should be eligible");
  Expect(
      item.at("role_reason").get<std::string>() == "eligible: no gpu, disk > 100 GB",
      "storage reason should not include a RAM threshold");
}

void TestDerivesComputeRole() {
  constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
  const json item = LoadSingleHostPayload(
      "compute-node",
      2,
      32ULL * kGiB,
      500ULL * kGiB);
  Expect(item.at("derived_role").get<std::string>() == "compute", "expected compute role");
  Expect(item.at("role_eligible").get<bool>(), "the compute role should be eligible");
  Expect(
      item.at("role_reason").get<std::string>() ==
          "eligible: gpu >= 1, ram >= 32 GB, disk > 100 GB",
      "the compute role should use 32 GB RAM threshold");
  Expect(
      item.at("storage_role_eligible").get<bool>(),
      "a compute node with storage capacity should also be storage-role eligible");
}

void TestDerivesComputeRoleWhenGpuMemoryMetricsUnavailable() {
  constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
  const json item = LoadSingleHostPayload(
      "compute-node-unified-gpu",
      1,
      128ULL * kGiB,
      500ULL * kGiB,
      0);
  Expect(
      item.at("derived_role").get<std::string>() == "compute",
      "backend-visible GPU should make the host eligible for compute even when VRAM counters are unavailable");
  Expect(item.at("role_eligible").get<bool>(), "the compute role should be eligible");
  Expect(
      item.at("capacity_summary").at("gpu_count").get<int>() == 1,
      "capacity summary should count GPUs with unavailable memory counters");
}

void TestDerivesIneligibleRole() {
  constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
  const json item = LoadSingleHostPayload(
      "ineligible-node",
      1,
      16ULL * kGiB,
      200ULL * kGiB);
  Expect(item.at("derived_role").get<std::string>() == "ineligible", "expected ineligible role");
  Expect(
      item.at("role_reason").get<std::string>() ==
          "gpu present but ram < 32 GB",
      "expected ineligible reason for low RAM");
  Expect(!item.at("role_eligible").get<bool>(), "ineligible role should not be eligible");
  Expect(
      !item.at("storage_role_eligible").get<bool>(),
      "ineligible node should not be storage-role eligible");
}

void TestHostRegistryPrunesExpiredLanPeers() {
  const std::string db_path = MakeTempDbPath("registry-prunes-expired-lan-peers");
  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHost(store, "buildhost", "/srv/buildhost");
  SeedHost(store, "store01", "/srv/store01");
  const std::string now = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();

  naim::HostPeerLinkRecord active_link;
  active_link.observer_node_name = "buildhost";
  active_link.peer_node_name = "store01";
  active_link.peer_endpoint = "http://10.101.21.252:29999";
  active_link.seen_udp = true;
  active_link.tcp_reachable = true;
  active_link.last_seen_at = now;
  active_link.last_probe_at = now;
  store.UpsertHostPeerLink(active_link);

  naim::HostPeerLinkRecord unregistered_link;
  unregistered_link.observer_node_name = "buildhost";
  unregistered_link.peer_node_name = "local-hostd";
  unregistered_link.peer_endpoint = "http://10.101.21.13:29999";
  unregistered_link.seen_udp = true;
  unregistered_link.tcp_reachable = true;
  unregistered_link.last_seen_at = now;
  unregistered_link.last_probe_at = now;
  store.UpsertHostPeerLink(unregistered_link);

  naim::HostPeerLinkRecord expired_link;
  expired_link.observer_node_name = "buildhost";
  expired_link.peer_node_name = "sandbox-old";
  expired_link.peer_endpoint = "http://10.101.21.40:29999";
  expired_link.seen_udp = true;
  expired_link.tcp_reachable = true;
  expired_link.last_seen_at = "2000-01-01 00:00:00";
  expired_link.last_probe_at = "2000-01-01 00:00:00";
  store.UpsertHostPeerLink(expired_link);

  const naim::controller::HostRegistryService service(db_path, TestEventSink());
  const json payload = service.BuildPayload("buildhost");
  const auto& lan_peers = payload.at("items").at(0).at("lan_peers");
  Expect(lan_peers.size() == 1, "host registry should expose only fresh LAN peers");
  Expect(
      lan_peers.at(0).at("peer_node_name").get<std::string>() == "store01",
      "host registry should keep the fresh storage peer");
  const auto& unregistered_lan_peers =
      payload.at("items").at(0).at("unregistered_lan_peers");
  Expect(
      unregistered_lan_peers.size() == 1,
      "host registry should move unregistered LAN peers to diagnostics");
  Expect(
      unregistered_lan_peers.at(0).at("peer_node_name").get<std::string>() ==
          "local-hostd",
      "host registry should keep local-hostd out of the registered LAN peer graph");
  Expect(
      store.LoadHostPeerLinks(
               std::optional<std::string>("buildhost"),
               std::optional<std::string>("sandbox-old"))
          .empty(),
      "expired LAN peer should be pruned from the store");
}

void TestResetOnboardingIssuesNewKeyAndClearsIdentity() {
  const std::string db_path = MakeTempDbPath("reset-onboarding");
  naim::ControllerStore store(db_path);
  store.Initialize();

  naim::RegisteredHostRecord host;
  host.node_name = "reset-node";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "disconnected";
  host.public_key_base64 = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=";
  host.controller_public_key_fingerprint = "old-controller-fingerprint";
  host.session_token = "old-session";
  host.session_expires_at = "2026-04-09 11:30:00";
  host.session_host_sequence = 7;
  host.session_controller_sequence = 9;
  host.capabilities_json = json{{"storage_root", "/srv/reset-node"}}.dump();
  host.derived_role = "compute";
  host.role_reason = "old role";
  host.storage_role_enabled = true;
  host.last_inventory_scan_at = "2026-04-09 11:30:00";
  host.last_session_at = "2026-04-09 11:30:00";
  host.last_heartbeat_at = "2026-04-09 11:30:00";
  store.UpsertRegisteredHost(host);

  const naim::controller::HostRegistryService service(db_path, TestEventSink());
  const json payload = service.ResetHostOnboardingPayload(
      "reset-node",
      std::make_optional<std::string>("operator requested reprovision"));

  Expect(payload.at("node_name").get<std::string>() == "reset-node", "reset node mismatch");
  Expect(
      payload.at("registration_state").get<std::string>() == "provisioned",
      "reset should provision host");
  Expect(
      payload.at("onboarding_state").get<std::string>() == "pending",
      "reset should create pending onboarding");
  Expect(
      !payload.at("onboarding_key").get<std::string>().empty(),
      "reset should return onboarding key");

  const auto updated = store.LoadRegisteredHost("reset-node");
  Expect(updated.has_value(), "reset host should still exist");
  Expect(updated->registration_state == "provisioned", "updated registration mismatch");
  Expect(updated->onboarding_state == "pending", "updated onboarding mismatch");
  Expect(!updated->onboarding_key_hash.empty(), "updated host should store key hash");
  Expect(updated->public_key_base64.empty(), "reset should clear public key");
  Expect(updated->session_state == "disconnected", "reset session state mismatch");
  Expect(updated->session_token.empty(), "reset should clear session token");
  Expect(updated->session_host_sequence == 0, "reset should clear host sequence");
  Expect(updated->session_controller_sequence == 0, "reset should clear controller sequence");
  Expect(updated->capabilities_json == "{}", "reset should clear capabilities");
  Expect(updated->derived_role == "ineligible", "reset should clear derived role");
  Expect(!updated->storage_role_enabled, "reset should disable storage role");

  const auto events = store.LoadEvents(std::nullopt, "reset-node", std::nullopt, "host-registry");
  Expect(events.size() == 1, "reset should append one host registry event");
  Expect(events.at(0).event_type == "reset-onboarding", "reset event type mismatch");
  Expect(events.at(0).severity == "warning", "reset event severity mismatch");
}

void TestSetHostStorageRole() {
  constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
  const std::string db_path = MakeTempDbPath("set-storage-role");
  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHost(store, "storage-toggle-node", "/srv/storage-toggle-node");
  SeedObservation(
      store,
      "storage-toggle-node",
      "/srv/storage-toggle-node",
      4,
      128ULL * kGiB,
      500ULL * kGiB,
      400ULL * kGiB);

  const naim::controller::HostRegistryService service(db_path, TestEventSink());
  const json enabled_payload = service.SetHostStorageRolePayload(
      "storage-toggle-node",
      true,
      std::make_optional<std::string>("operator enabled storage role"));
  Expect(
      enabled_payload.at("storage_role_enabled").get<bool>(),
      "storage role should be enabled");
  auto updated = store.LoadRegisteredHost("storage-toggle-node");
  Expect(updated.has_value(), "storage role host should still exist");
  Expect(updated->storage_role_enabled, "storage role flag should persist");
  const json listed =
      service.BuildPayload(std::make_optional<std::string>("storage-toggle-node"))
          .at("items")
          .at(0);
  Expect(
      listed.at("storage_role_enabled").get<bool>(),
      "host listing should expose enabled storage role");
  Expect(
      listed.at("storage_role_eligible").get<bool>(),
      "host listing should expose storage eligibility");

  const json disabled_payload = service.SetHostStorageRolePayload(
      "storage-toggle-node",
      false,
      std::nullopt);
  Expect(
      !disabled_payload.at("storage_role_enabled").get<bool>(),
      "storage role should be disabled");
}

void TestResetOnboardingRejectsConnectedHost() {
  const std::string db_path = MakeTempDbPath("reset-connected");
  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHost(store, "connected-node", "/srv/connected-node");

  const naim::controller::HostRegistryService service(db_path, TestEventSink());
  bool threw = false;
  try {
    (void)service.ResetHostOnboardingPayload("connected-node", std::nullopt);
  } catch (const std::exception& error) {
    threw = std::string(error.what()).find("connected") != std::string::npos;
  }
  Expect(threw, "reset should reject connected host");
}

void TestResetOnboardingRejectsActiveAssignments() {
  const std::string db_path = MakeTempDbPath("reset-active-assignment");
  naim::ControllerStore store(db_path);
  store.Initialize();

  naim::RegisteredHostRecord host;
  host.node_name = "assigned-node";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "disconnected";
  store.UpsertRegisteredHost(host);

  naim::HostAssignment assignment;
  assignment.node_name = "assigned-node";
  assignment.plane_name = "plane-a";
  assignment.desired_generation = 1;
  assignment.assignment_type = "apply-desired-state";
  assignment.desired_state_json = "{}";
  assignment.status = naim::HostAssignmentStatus::Pending;
  store.EnqueueHostAssignments({assignment});

  const naim::controller::HostRegistryService service(db_path, TestEventSink());
  bool threw = false;
  try {
    (void)service.ResetHostOnboardingPayload("assigned-node", std::nullopt);
  } catch (const std::exception& error) {
    threw = std::string(error.what()).find("assignments") != std::string::npos;
  }
  Expect(threw, "reset should reject active host assignments");
}

// A manifest without a required field queues nothing.
void TestManagedReleaseRolloutChecksTheManifest() {
  const std::string db_path = MakeTempDbPath("managed-release-rollout-manifest");
  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHost(store, "connected-a", "/srv/connected-a");
  const json images{{"hostd", "hostd@sha256:1"}};
  for (const json& manifest :
       {json(nullptr), json::array(), json{{"images", images}},
        json{{"tag", 1}, {"images", images}}, json{{"tag", "r1"}},
        json{{"tag", "r1"}, {"images", json::object()}},
        json{{"tag", "r1"}, {"images", {{"hostd", 1}}}},
        json{{"tag", "r1"}, {"images", {{"hostd", "hostd:1"}, {"naim-cli", ""}}}},
        json{{"tag", "r1"}, {"images", {{"web-ui", "web-ui:1"}}}},
        json{{"tag", "r1"}, {"images", images}, {"gpu_backend", 1}}}) {
    bool refused = false;
    try {
      (void)ManagedReleaseRollout(db_path).Start(manifest, "test", std::nullopt);
    } catch (const std::invalid_argument&) {
      refused = true;
    }
    Expect(refused, "the rollout must refuse the manifest " + manifest.dump());
  }
  Expect(store.LoadHostAssignments(std::nullopt, std::nullopt, std::nullopt).empty(),
         "a refused manifest must not queue an update");
}

void TestStartManagedReleaseRollout() {
  const std::string db_path = MakeTempDbPath("start-managed-release-rollout");
  const fs::path manifest_path =
      fs::temp_directory_path() /
      ("naim-host-registry-tests-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())) /
      "notify-release-manifest.json";
  fs::create_directories(manifest_path.parent_path());
  {
    std::ofstream out(manifest_path);
    out << R"({
  "registry": "registry.example.org",
  "project": "naim",
  "tag": "abc123",
  "images": {
    "hostd": "registry.example.org/naim/hostd@sha256:deadbeef",
    "knowledge-runtime": "registry.example.org/naim/knowledge-runtime@sha256:cafebabe"
  }
})";
  }

  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHost(store, "connected-a", "/srv/connected-a");
  SeedHost(store, "connected-b", "/srv/connected-b");
  // A node that went away keeps the session state "connected".
  SeedHost(store, "disconnected-c", "/srv/disconnected-c");
  auto disconnected = *store.LoadRegisteredHost("disconnected-c");
  disconnected.last_heartbeat_at = naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(-600);
  store.UpsertRegisteredHost(disconnected);
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path,
      naim::controller::KnowledgeVaultServiceRecord{
          "kv_default",
          "connected-b",
          "registry.example.org/naim/knowledge-runtime:latest",
          "127.0.0.1",
          18200,
          json{{"service_id", "kv_default"},
               {"node_name", "connected-b"},
               {"image", "registry.example.org/naim/knowledge-runtime:latest"},
               {"endpoint_host", "127.0.0.1"},
               {"endpoint_port", 18200},
               {"storage_root", "/srv/connected-b"}}
              .dump(),
          "ready",
          "",
          "schema-v1",
          "epoch-1",
          5,
      });

  const json payload =
      ManagedReleaseRollout(db_path).Start(
          ManagedReleaseRollout::LoadManifest(manifest_path.string()), manifest_path.string(),
          std::nullopt);

  Expect(payload.at("release_tag").get<std::string>() == "abc123", "release tag mismatch");
  Expect(payload.at("targeted_count").get<int>() == 2, "expected two connected hosts");
  Expect(
      payload.at("knowledge_vault_apply_count").get<int>() == 1,
      "expected one knowledge vault refresh");

  const auto connected_a_assignments =
      store.LoadHostAssignments("connected-a", naim::HostAssignmentStatus::Pending);
  Expect(connected_a_assignments.size() == 1, "connected host should receive one assignment");
  Expect(
      connected_a_assignments.front().assignment_type == "hostd-self-update",
      "assignment type mismatch");
  const json connected_a_payload =
      json::parse(connected_a_assignments.front().desired_state_json);
  Expect(
      connected_a_payload.at("hostd_image").get<std::string>() ==
          "registry.example.org/naim/hostd@sha256:deadbeef",
      "hostd image mismatch");

  Expect(payload.at("skipped_nodes") == json::array({{{"node_name", "disconnected-c"},
                                                      {"program", "hostd"},
                                                      {"gpu_backend", "cuda"},
                                                      {"reason", "node_not_connected"}}}),
         "the answer must name the node that is not connected");
  Expect(payload.at("skipped_knowledge_vault_services").empty(), "no vault is skipped");

  const auto disconnected_assignments =
      store.LoadHostAssignments("disconnected-c", naim::HostAssignmentStatus::Pending);
  Expect(disconnected_assignments.empty(), "disconnected host should not receive rollout");

  const auto connected_b_assignments =
      store.LoadHostAssignments("connected-b", naim::HostAssignmentStatus::Pending);
  Expect(connected_b_assignments.size() == 2, "connected-b should receive hostd and knowledge");
  bool found_knowledge_assignment = false;
  for (const auto& assignment : connected_b_assignments) {
    if (assignment.assignment_type != "knowledge-vault-apply") {
      continue;
    }
    found_knowledge_assignment = true;
    const json knowledge_payload = json::parse(assignment.desired_state_json);
    Expect(
        knowledge_payload.at("image").get<std::string>() ==
            "registry.example.org/naim/knowledge-runtime@sha256:cafebabe",
        "knowledge runtime image mismatch");
  }
  Expect(found_knowledge_assignment, "expected knowledge-vault-apply assignment");
}

void TestCurrentStorageRootOverridesRegistration() {
  const auto db_path = MakeTempDbPath("storage-root-change");
  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHost(store, "storage-test", "/srv/previous");
  SeedObservation(store, "storage-test", "/srv/current", 0, 64ULL << 30, 1000ULL << 30, 800ULL << 30);
  const naim::controller::HostRegistryService service(db_path, TestEventSink());
  const auto payload = service.BuildPayload("storage-test");
  Expect(payload.at("items").at(0).at("capacity_summary").at("storage_root") == "/srv/current",
         "current storage inventory must override the registration root");
}

void TestPayloadShowsLinkAddress() {
  const auto db_path = MakeTempDbPath("link-address");
  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHost(store, "with-link", "/srv/with-link");
  SeedHost(store, "without-link", "/srv/without-link");
  auto host = store.LoadRegisteredHost("with-link");
  Expect(host.has_value(), "seeded host must load");
  host->capabilities_json =
      json{{"storage_root", "/srv/with-link"}, {"link_address", "10.102.0.2"}}.dump();
  store.UpsertRegisteredHost(*host);

  const naim::controller::HostRegistryService service(db_path, TestEventSink());
  Expect(service.BuildPayload("with-link").at("items").at(0).at("link_address") == "10.102.0.2",
         "the host payload must show the link address from the heartbeat");
  Expect(service.BuildPayload("without-link").at("items").at(0).at("link_address").is_null(),
         "a host without a link address must show null");
}

void TestSetHostPool() {
  const auto db_path = MakeTempDbPath("set-pool");
  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHost(store, "pool-node", "/srv/pool-node");
  const naim::controller::HostRegistryService service(db_path, TestEventSink());
  Expect(service.BuildPayload("pool-node").at("items").at(0).at("pool").is_null(),
         "a node without a pool must show null");

  Expect(service.SetHostPoolPayload("pool-node", "rack-a").at("pool") == "rack-a",
         "the pool answer must show the new pool");
  Expect(store.LoadRegisteredHost("pool-node")->pool == "rack-a", "the pool must persist");
  Expect(service.BuildPayload("pool-node").at("items").at(0).at("pool") == "rack-a",
         "the host listing must show the pool");

  // A new heartbeat writes the host again; the pool must stay.
  auto host = store.LoadRegisteredHost("pool-node");
  host->status_message = "heartbeat";
  store.UpsertRegisteredHost(*host);
  Expect(store.LoadRegisteredHost("pool-node")->pool == "rack-a",
         "a host update must not clear the pool");

  bool rejected = false;
  try {
    service.SetHostPoolPayload("pool-node", "Rack A");
  } catch (const std::invalid_argument&) {
    rejected = true;
  }
  Expect(rejected, "a bad pool name must be rejected");
  bool unknown = false;
  try {
    service.SetHostPoolPayload("missing-node", "rack-a");
  } catch (const std::out_of_range&) {
    unknown = true;
  }
  Expect(unknown, "an unknown node must be rejected");

  Expect(service.SetHostPoolPayload("pool-node", "").at("pool").is_null(),
         "an empty pool must remove the pool");
  Expect(store.LoadRegisteredHost("pool-node")->pool.empty(), "the pool was not removed");
}

}  // namespace

// Each host updates to the hostd build of the GPU backend that it reports.
void TestManagedReleaseRolloutPerBackend() {
  const std::string db_path = MakeTempDbPath("managed-release-rollout-backend");
  const fs::path manifest_path =
      fs::temp_directory_path() /
      ("naim-host-registry-tests-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())) /
      "backend-release-manifest.json";
  fs::create_directories(manifest_path.parent_path());
  {
    std::ofstream out(manifest_path);
    out << R"({
  "tag": "abc123",
  "images": {
    "hostd": "registry.example.org/naim/hostd@sha256:cuda",
    "hostd-vulkan": "registry.example.org/naim/hostd@sha256:vulkan"
  }
})";
  }
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto seed = [&](const std::string& node_name,
                        const std::string& backend,
                        const std::string& source = "test") {
    SeedHost(store, node_name, "/srv/" + node_name);
    if (backend.empty() && source == "test") {
      return;
    }
    naim::HostObservation observation;
    observation.node_name = node_name;
    observation.status = naim::HostObservationStatus::Idle;
    observation.heartbeat_at = "2026-12-13 12:00:00";
    naim::GpuTelemetrySnapshot gpu;
    gpu.source = source;
    gpu.backend = backend;
    observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(gpu);
    store.UpsertHostObservation(observation);
  };
  seed("cuda-a", "cuda");
  seed("vulkan-b", "vulkan");
  seed("rocm-c", "rocm");
  seed("old-d", "");
  // An older ROCm hostd reports no backend field, only its telemetry source.
  seed("old-rocm-e", "", "ROCm AMDSMI");

  const json payload =
      ManagedReleaseRollout(db_path).Start(
          ManagedReleaseRollout::LoadManifest(manifest_path.string()), manifest_path.string(),
          std::nullopt);
  const auto image_of = [&](const std::string& node_name) {
    const auto assignments =
        store.LoadHostAssignments(node_name, naim::HostAssignmentStatus::Pending);
    return assignments.empty()
               ? std::string()
               : json::parse(assignments.front().desired_state_json)
                     .at("hostd_image")
                     .get<std::string>();
  };
  Expect(image_of("cuda-a") == "registry.example.org/naim/hostd@sha256:cuda",
         "a CUDA host must get the CUDA hostd");
  Expect(image_of("vulkan-b") == "registry.example.org/naim/hostd@sha256:vulkan",
         "a Vulkan host must get the Vulkan hostd");
  Expect(image_of("old-d") == "registry.example.org/naim/hostd@sha256:cuda",
         "a host that reports no backend must get the release backend");
  Expect(image_of("rocm-c").empty() && image_of("old-rocm-e").empty(),
         "a ROCm host must not get a hostd of another backend");
  Expect(payload.at("targeted_count").get<int>() == 3 &&
             payload.at("skipped_nodes").size() == 2,
         "the ROCm hosts must be listed as skipped");
  fs::remove_all(manifest_path.parent_path());
}

// A node gets the image of the program that it runs.
void TestManagedReleaseRolloutPerProgram() {
  const std::string db_path = MakeTempDbPath("managed-release-rollout-program");
  naim::ControllerStore store(db_path);
  store.Initialize();
  for (const std::string name : {"old-a", "cli-b"}) {
    SeedHost(store, name, "/srv/" + name);
  }
  auto host = *store.LoadRegisteredHost("cli-b");
  host.capabilities_json = json{{"program", "naim-cli"}}.dump();
  store.UpsertRegisteredHost(host);
  const auto start = [&](const json& images) {
    return ManagedReleaseRollout(db_path).Start({{"tag", "r1"}, {"images", images}}, "test",
                                                std::nullopt);
  };
  const auto skipped = [](const std::string& node, const std::string& program) {
    return json::array({{{"node_name", node},
                         {"program", program},
                         {"gpu_backend", "cuda"},
                         {"reason", "no_image"}}});
  };

  auto answer = start({{"hostd", "hostd:1"}});
  Expect(answer.at("targeted_nodes") == json::array({"old-a"}) &&
             answer.at("skipped_nodes") == skipped("cli-b", "naim-cli") &&
             answer.at("hostd_image") == "hostd:1" && !answer.contains("cli_image"),
         "a release with hostd only: " + answer.dump());
  answer = start({{"naim-cli", "naim-cli:1"}});
  Expect(answer.at("targeted_nodes") == json::array({"cli-b"}) &&
             answer.at("skipped_nodes") == skipped("old-a", "hostd"),
         "a release with naim-cli only: " + answer.dump());
  answer = start({{"naim-cli", "naim-cli:2"}, {"hostd", "hostd:2"}});
  Expect(answer.at("targeted_count") == 2 && answer.at("skipped_nodes").empty(),
         "a release with both programs: " + answer.dump());
  for (const std::string name : {"old-a", "cli-b"}) {
    const auto pending = store.LoadHostAssignments(name, naim::HostAssignmentStatus::Pending);
    Expect(pending.size() == 1, "the new release must replace the queued update");
    const auto payload = json::parse(pending.front().desired_state_json);
    Expect(payload.at("hostd_image") == "hostd:2" && payload.at("cli_image") == "naim-cli:2",
           "wrong images for the node " + name);
  }
  answer = start({{"naim-cli-vulkan", "naim-cli-vulkan:1"}});
  Expect(answer.at("targeted_nodes").empty() && answer.at("skipped_nodes").size() == 2,
         "a release for another GPU backend must name the nodes without an image: " + answer.dump());
  answer = start({{"knowledge-runtime", "knowledge:1"}});
  Expect(answer.at("targeted_nodes").empty() && answer.at("skipped_nodes").empty(),
         "a release of the Knowledge Vault does not concern the programs of the nodes");
}

// Each vault gets the image, and the answer names each vault that does not.
void TestManagedReleaseRolloutOfKnowledgeVaults() {
  const std::string db_path = MakeTempDbPath("managed-release-rollout-vaults");
  naim::ControllerStore store(db_path);
  store.Initialize();
  SeedHost(store, "on", "/srv/on");
  SeedHost(store, "off", "/srv/off");
  auto off = *store.LoadRegisteredHost("off");
  off.session_expires_at = naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(-600);
  store.UpsertRegisteredHost(off);
  const naim::controller::KnowledgeVaultServiceRepository repository;
  for (const auto& [id, node] : {std::pair<std::string, std::string>{"kv_a", "on"},
                                 {"kv_b", "on"}, {"kv_c", "off"}, {"kv_d", "gone"}, {"kv_e", ""}}) {
    naim::controller::KnowledgeVaultServiceRecord vault;
    vault.service_id = id;
    vault.node_name = node;
    vault.image = "knowledge:0";
    vault.status = "ready";
    repository.UpsertService(db_path, vault);
  }
  const auto answer = ManagedReleaseRollout(db_path).Start(
      {{"tag", "r1"}, {"images", {{"knowledge-runtime", "knowledge:1"}}}}, "test", std::nullopt);
  Expect(answer.at("knowledge_vault_apply_count") == 2, "two vaults must get the image");
  for (const std::string id : {"kv_a", "kv_b"}) {
    Expect(repository.LoadService(db_path, id)->image == "knowledge:1", "wrong image of " + id);
  }
  const auto skipped = [](const std::string& id, const std::string& node,
                          const std::string& reason) {
    return json{{"service_id", id}, {"node_name", node}, {"reason", reason}};
  };
  Expect(answer.at("skipped_knowledge_vault_services") ==
             json::array({skipped("kv_c", "off", "node_not_connected"),
                          skipped("kv_d", "gone", "node_not_registered"),
                          skipped("kv_e", "", "node_not_registered")}),
         "the answer must name each skipped vault: " + answer.dump());
  const auto offline = repository.LoadService(db_path, "kv_c");
  Expect(offline->image == "knowledge:0" && offline->status == "ready",
         "the record of a skipped vault must not change");
}

int host_registry_service_tests() {
  TestCurrentStorageRootOverridesRegistration();
  TestPayloadShowsLinkAddress();
  TestDerivesStorageRole();
  TestDerivesComputeRole();
  TestDerivesComputeRoleWhenGpuMemoryMetricsUnavailable();
  TestDerivesIneligibleRole();
  TestHostRegistryPrunesExpiredLanPeers();
  TestSetHostStorageRole();
  TestSetHostPool();
  TestResetOnboardingIssuesNewKeyAndClearsIdentity();
  TestResetOnboardingRejectsConnectedHost();
  TestResetOnboardingRejectsActiveAssignments();
  TestManagedReleaseRolloutChecksTheManifest();
  TestStartManagedReleaseRollout();
  TestManagedReleaseRolloutPerProgram();
  TestManagedReleaseRolloutOfKnowledgeVaults();
  TestManagedReleaseRolloutPerBackend();
  std::cout << "host registry service tests passed\n";
  return 0;
}
