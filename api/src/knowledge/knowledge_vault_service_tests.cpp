#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <sqlite3.h>

#include "default_settings.h"
#include "naim/api/knowledge/knowledge_vault_http_reply.h"
#include "naim/api/knowledge/knowledge_vault_http_service.h"
#include "naim/api/knowledge/knowledge_vault_request_reader.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/knowledge/knowledge_vault_service.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store.h"

using naim::HttpRequest;
using naim::HttpResponse;

namespace fs = std::filesystem;

namespace {

// The JSON body of a test request, as the API handler parses it.
nlohmann::json Body(const HttpRequest& request) {
  return request.body.empty() ? nlohmann::json::object() : nlohmann::json::parse(request.body);
}

// The HTTP response that the API handler builds from a service result.
HttpResponse ToResponse(const naim::controller::ServiceResult& result) {
  return naim::controller::KnowledgeVaultHttpReply::Of(result);
}

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string MakeTempDbPath(const std::string& test_name) {
  const auto unique_suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root =
      fs::temp_directory_path() /
      ("naim-knowledge-vault-service-tests-" + std::to_string(unique_suffix)) /
      test_name;
  std::error_code error;
  fs::remove_all(root, error);
  error.clear();
  fs::create_directories(root, error);
  Expect(!error, "failed to create test database directory: " + error.message());
  return (root / "controller.sqlite").string();
}

naim::controller::KnowledgeVaultServiceRecord BuildServiceRecord() {
  naim::controller::KnowledgeVaultServiceRecord record;
  record.service_id = "kv_default";
  record.node_name = "store01";
  record.image = "localhost:5000/naim/knowledge-runtime:latest";
  record.endpoint_host = "127.0.0.1";
  record.endpoint_port = 18200;
  record.status = "starting";
  return record;
}

naim::controller::KnowledgeVaultServiceRecord BuildReadyServiceRecord() {
  auto record = BuildServiceRecord();
  record.status = "ready";
  record.schema_version = "knowledge.v1";
  record.index_epoch = "idx_0";
  record.updated_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  return record;
}

void SeedApplyAssignment(
    const std::string& db_path,
    naim::HostAssignmentStatus status,
    const std::string& status_message = "") {
  naim::ControllerStore store(db_path);
  store.Initialize();

  naim::HostAssignment assignment;
  assignment.node_name = "store01";
  assignment.plane_name = "knowledge-vault:kv_default";
  assignment.assignment_type = "knowledge-vault-apply";
  assignment.desired_state_json = "{}";
  assignment.status = naim::HostAssignmentStatus::Pending;
  assignment.status_message = "";
  assignment.attempt_count = 0;
  assignment.max_attempts = 3;
  store.EnqueueHostAssignments({assignment}, "test");
  if (status != naim::HostAssignmentStatus::Pending) {
    const auto assignments = store.LoadHostAssignments(
        assignment.node_name,
        naim::HostAssignmentStatus::Pending,
        assignment.plane_name);
    Expect(!assignments.empty(), "expected seeded assignment");
    store.UpdateHostAssignmentStatus(assignments.back().id, status, status_message);
  }
}

std::size_t CountAssignments(const std::string& db_path) {
  naim::ControllerStore store(db_path);
  store.Initialize();
  return store.LoadHostAssignments(std::nullopt, std::nullopt, std::nullopt).size();
}

naim::DesiredState BuildKnowledgePlaneState();

void SeedStorageHost(
    const std::string& db_path,
    const std::string& node_name,
    const std::string& advertised_address,
    const std::string& storage_root,
    bool fresh_session = true) {
  naim::ControllerStore store(db_path);
  store.Initialize();

  naim::RegisteredHostRecord host;
  host.node_name = node_name;
  host.advertised_address = advertised_address;
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "connected";
  host.transport_mode = "out";
  host.execution_mode = "mixed";
  host.derived_role = "storage";
  host.storage_role_enabled = true;
  host.session_expires_at =
      fresh_session
          ? naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(600)
          : naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(-600);
  host.last_heartbeat_at =
      fresh_session
          ? naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp()
          : naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(-600);
  host.capabilities_json = nlohmann::json{{"storage_root", storage_root}}.dump();
  store.UpsertRegisteredHost(host);
}

void SeedWorkerHost(
    const std::string& db_path,
    const std::string& node_name,
    const std::string& storage_root) {
  naim::ControllerStore store(db_path);
  store.Initialize();

  naim::RegisteredHostRecord host;
  host.node_name = node_name;
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "connected";
  host.transport_mode = "out";
  host.execution_mode = "mixed";
  host.derived_role = "compute";
  host.storage_role_enabled = false;
  host.session_expires_at =
      naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(600);
  host.last_heartbeat_at =
      naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  host.capabilities_json = nlohmann::json{
      {"storage_root", storage_root},
      {"storage_total_bytes", 500ULL * 1024ULL * 1024ULL * 1024ULL},
      {"storage_free_bytes", 400ULL * 1024ULL * 1024ULL * 1024ULL},
  }.dump();
  store.UpsertRegisteredHost(host);
}

void SeedProxyAssignment(const std::string& db_path, const std::string& plane_name) {
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::HostAssignment assignment;
  assignment.node_name = "store01";
  assignment.plane_name = plane_name;
  assignment.assignment_type = "runtime-http-proxy";
  assignment.desired_state_json = "{}";
  assignment.status = naim::HostAssignmentStatus::Pending;
  assignment.status_message = "test pending proxy";
  store.EnqueueHostAssignments({assignment}, "test");
}

std::size_t CountAssignmentsWithStatus(
    const std::string& db_path,
    naim::HostAssignmentStatus status) {
  naim::ControllerStore store(db_path);
  store.Initialize();
  return store.LoadHostAssignments(std::nullopt, status, std::nullopt).size();
}

void TestApplyUsesLoopbackEndpointByDefault() {
  const std::string db_path = MakeTempDbPath("apply-loopback");
  SeedStorageHost(
      db_path,
      "store01",
      "192.0.2.81",
      "/srv/naim-storage");

  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/apply";
  request.headers["Content-Type"] = "application/json";
  request.body = R"({"service_id":"kv_default","node_name":"store01"})";

  const auto response = ToResponse(
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.ApplyService(
          db_path, Body(request)));
  Expect(response.status_code == 202, "knowledge vault apply should be queued");

  const auto record =
      naim::controller::KnowledgeVaultServiceRepository{}.LoadService(db_path, "kv_default");
  Expect(record.has_value(), "knowledge vault service should be recorded");
  Expect(
      record->endpoint_host == "127.0.0.1",
      "knowledge vault apply should default to node-local loopback endpoint");

  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto assignments = store.LoadHostAssignments(
      std::optional<std::string>("store01"),
      std::nullopt,
      std::optional<std::string>("knowledge-vault:kv_default"));
  Expect(assignments.size() == 1, "knowledge vault apply should enqueue one assignment");
  const auto desired_state = nlohmann::json::parse(assignments.at(0).desired_state_json);
  Expect(
      desired_state.value("endpoint_host", std::string{}) == "127.0.0.1",
      "knowledge vault assignment should carry loopback endpoint");
}

void TestApplyPrivateEndpointHosts() {
  const auto db_path = MakeTempDbPath("apply-private-endpoints");
  SeedStorageHost(db_path, "store01", "192.0.2.10", "/srv/store01");
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/apply";
  request.headers["Content-Type"] = "application/json";
  request.body =
      R"({"service_id":"kv_default","node_name":"store01","endpoint_host":"10.102.0.4","additional_endpoint_hosts":["10.101.23.2"]})";
  const auto response = ToResponse(
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.ApplyService(
          db_path, Body(request)));
  Expect(response.status_code == 202, "private WireGuard endpoint should be queued");
  const auto record = naim::controller::KnowledgeVaultServiceRepository{}.LoadService(
      db_path, "kv_default");
  const auto desired = nlohmann::json::parse(record->desired_state_json);
  Expect(desired.at("additional_endpoint_hosts").at(0) == "10.101.23.2",
         "host assignment must carry the direct WireGuard endpoint");

  const auto rejected_db = MakeTempDbPath("apply-public-extra-endpoint");
  SeedStorageHost(rejected_db, "store01", "192.0.2.10", "/srv/store01");
  request.body =
      R"({"service_id":"kv_default","node_name":"store01","additional_endpoint_hosts":["203.0.113.10"]})";
  const auto rejected = ToResponse(
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.ApplyService(
          rejected_db, Body(request)));
  Expect(rejected.status_code == 400 &&
             !naim::controller::KnowledgeVaultServiceRepository{}
                  .LoadService(rejected_db, "kv_default").has_value(),
         "a public extra endpoint must not publish the Vault or create an assignment");
}

void TestApplyKeepsPinnedImage() {
  const auto db_path = MakeTempDbPath("apply-pinned-image");
  SeedStorageHost(db_path, "store01", "192.0.2.10", "/srv/store01");
  auto existing = BuildReadyServiceRecord();
  existing.image = "localhost:5000/naim/knowledge-runtime@sha256:"
                   "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(db_path, existing);
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/apply";
  request.body = R"({"service_id":"kv_default","node_name":"store01","endpoint_host":"10.102.0.4"})";
  const auto response = ToResponse(
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.ApplyService(
          db_path, Body(request)));
  Expect(response.status_code == 202, "route update should be queued");
  const auto current = naim::controller::KnowledgeVaultServiceRepository{}.LoadService(
      db_path, "kv_default");
  Expect(current.has_value() && current->image == existing.image,
         "route update must keep the current pinned Knowledge Vault image");
}

void TestReadOnlyArchiveRequiresLoopback() {
  const auto db_path = MakeTempDbPath("archive-loopback");
  SeedStorageHost(db_path, "store01", "192.0.2.10", "/srv/store01");
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/apply";
  request.body = R"({"service_id":"kv_archive","node_name":"store01","read_only":true,"endpoint_host":"10.102.0.4"})";
  const auto network_response = ToResponse(
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.ApplyService(
          db_path, Body(request)));
  Expect(network_response.status_code == 400,
         "read-only archive must not publish a direct network listener");
  request.body = R"({"service_id":"kv_archive","node_name":"store01","read_only":true,"additional_endpoint_hosts":["10.101.23.2"]})";
  const auto extra_response = ToResponse(
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.ApplyService(
          db_path, Body(request)));
  Expect(extra_response.status_code == 400,
         "read-only archive must not publish an extra network listener");
  Expect(!naim::controller::KnowledgeVaultServiceRepository{}
              .LoadService(db_path, "kv_archive")
              .has_value(),
         "rejected archive publication must not change placement");
}

void TestApplyRejectsUnverifiedRelocation() {
  const auto db_path = MakeTempDbPath("apply-reject-relocation");
  SeedStorageHost(db_path, "store01", "192.0.2.10", "/srv/store01");
  SeedStorageHost(db_path, "storage2", "192.0.2.11", "/srv/storage2");
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path, BuildReadyServiceRecord());

  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/apply";
  request.headers["Content-Type"] = "application/json";
  request.body = R"({"service_id":"kv_default","node_name":"storage2"})";
  const auto response = ToResponse(
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.ApplyService(
          db_path, Body(request)));
  Expect(response.status_code == 409, "relocation without migration proof must be blocked");
  const auto record = naim::controller::KnowledgeVaultServiceRepository{}.LoadService(
      db_path, "kv_default");
  Expect(record.has_value() && record->node_name == "store01",
         "rejected relocation must preserve the existing owner");
  Expect(CountAssignments(db_path) == 0,
         "rejected relocation must not queue a host assignment");
}

void TestStaleStatusCannotRewritePlacement() {
  const auto db_path = MakeTempDbPath("stale-placement-status");
  auto record = BuildReadyServiceRecord();
  record.placement_generation = 3;
  record.lineage_id = "lineage-3";
  record.head_event_hash = "head-3";
  naim::controller::KnowledgeVaultServiceRepository repository;
  repository.UpsertService(db_path, record);

  const auto stale = nlohmann::json{{"status", "ready"},
                                    {"lineage_id", "old-lineage"}};
  Expect(!repository.UpdateServiceStatus(db_path, "kv_default", stale, 2),
         "old status probe must not change a newer placement");
  Expect(!repository.MarkServiceUnavailable(db_path, "kv_default", "old error", 2),
         "old failure probe must not change a newer placement");
  Expect(repository.UpdateServiceStatus(
             db_path, "kv_default", nlohmann::json{{"status", "ready"}}, 3),
         "current status probe should update the current placement");
  const auto current = repository.LoadService(db_path, "kv_default");
  Expect(current.has_value() && current->status == "ready" &&
             current->lineage_id == "lineage-3" &&
             current->head_event_hash == "head-3",
         "partial status must preserve lineage and head metadata");
}

void TestEnsureServiceForKnowledgeDesiredState() {
  const std::string db_path = MakeTempDbPath("ensure-desired-state");
  SeedStorageHost(
      db_path,
      "store01",
      "192.0.2.81",
      "/srv/naim-storage");

  auto desired_state = BuildKnowledgePlaneState();
  const auto result = naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
                          .EnsureServiceForDesiredState(db_path, desired_state, "test");
  Expect(result.value("status", std::string{}) == "queued", "ensure should queue missing service");
  Expect(
      result.value("service_id", std::string{}) == "kv_default",
      "ensure should use default service id");

  const auto record =
      naim::controller::KnowledgeVaultServiceRepository{}.LoadService(db_path, "kv_default");
  Expect(record.has_value(), "ensure should record knowledge vault service");
  Expect(record->node_name == "store01", "ensure should select storage node");
  Expect(CountAssignments(db_path) == 1, "ensure should enqueue one assignment");

  const auto second_result =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
          .EnsureServiceForDesiredState(db_path, desired_state, "test");
  Expect(
      second_result.value("status", std::string{}) == "exists",
      "second ensure should reuse existing service");
  Expect(CountAssignments(db_path) == 1, "second ensure should not enqueue duplicate assignment");
}

void TestEnsureServiceReportsMissingStorageWithoutThrowing() {
  const std::string db_path = MakeTempDbPath("ensure-missing-storage");

  const auto result =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
          .EnsureServiceForDesiredState(db_path, BuildKnowledgePlaneState(), "test");
  Expect(
      result.value("status", std::string{}) == "unavailable",
      "ensure should report unavailable when no storage node is ready");
  Expect(CountAssignments(db_path) == 0, "unavailable ensure should not enqueue assignments");
}

void TestEnsureServiceIgnoresExpiredStorageHost() {
  const std::string db_path = MakeTempDbPath("ensure-expired-storage");
  SeedStorageHost(
      db_path,
      "store01",
      "192.0.2.81",
      "/srv/naim-storage",
      false);

  const auto result =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
          .EnsureServiceForDesiredState(db_path, BuildKnowledgePlaneState(), "test");
  Expect(
      result.value("status", std::string{}) == "unavailable",
      "ensure should ignore storage hosts with stale hostd sessions");
  Expect(CountAssignments(db_path) == 0, "expired storage host should not receive assignments");
}

void TestEnsureServiceRequiresStorageRole() {
  const std::string db_path = MakeTempDbPath("ensure-worker-failover");
  SeedStorageHost(
      db_path,
      "store01",
      "192.0.2.81",
      "/srv/naim-storage",
      false);
  SeedWorkerHost(db_path, "worker1", "/srv/naim-worker");

  const auto result =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
          .EnsureServiceForDesiredState(db_path, BuildKnowledgePlaneState(), "test");
  Expect(result.value("status", std::string{}) == "unavailable",
         "unselected Worker must not become a Knowledge Vault owner");
  Expect(CountAssignments(db_path) == 0,
         "unselected Worker must not receive a Knowledge Vault assignment");
}

void TestEnsureServiceUsesStorageEnabledWorker() {
  const auto db_path = MakeTempDbPath("ensure-storage-enabled-worker");
  SeedWorkerHost(db_path, "worker1", "/srv/naim-worker");
  naim::ControllerStore store(db_path);
  store.Initialize();
  auto host = store.LoadRegisteredHost("worker1");
  Expect(host.has_value(), "worker fixture should exist");
  host->storage_role_enabled = true;
  store.UpsertRegisteredHost(*host);

  const auto result = naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
                          .EnsureServiceForDesiredState(db_path, BuildKnowledgePlaneState(), "test");
  Expect(result.value("status", std::string{}) == "queued" &&
             result.value("node_name", std::string{}) == "worker1",
         "explicit storage role may host a Knowledge Vault");
}

void TestEnsureServiceKeepsUnavailableStorageOwner() {
  const std::string db_path = MakeTempDbPath("reassign-worker-failover");
  SeedStorageHost(
      db_path,
      "store01",
      "192.0.2.81",
      "/srv/naim-storage",
      false);
  SeedWorkerHost(db_path, "worker1", "/srv/naim-worker");
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path,
      BuildReadyServiceRecord());
  SeedApplyAssignment(db_path, naim::HostAssignmentStatus::Pending);

  const auto result =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
          .EnsureServiceForDesiredState(db_path, BuildKnowledgePlaneState(), "test");
  Expect(result.value("status", std::string{}) == "unavailable",
         "existing unavailable service should require explicit recovery");
  Expect(result.value("node_name", std::string{}) == "store01",
         "unavailable service should retain its durable owner");
  const auto record =
      naim::controller::KnowledgeVaultServiceRepository{}.LoadService(
          db_path,
          "kv_default");
  Expect(
      record.has_value() && record->node_name == "store01",
      "Knowledge Vault routing should remain on the owner");
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto old_pending = store.LoadHostAssignments(
      std::make_optional<std::string>("store01"),
      naim::HostAssignmentStatus::Pending,
      std::make_optional<std::string>("knowledge-vault:kv_default"));
  Expect(old_pending.size() == 1 &&
             old_pending.front().assignment_type == "knowledge-vault-apply",
         "unavailable owner should retain its pending apply assignment");
  const auto old_superseded = store.LoadHostAssignments(
      std::make_optional<std::string>("store01"),
      naim::HostAssignmentStatus::Superseded,
      std::make_optional<std::string>("knowledge-vault:kv_default"));
  Expect(old_superseded.empty(),
         "unavailable owner should not lose its pending apply assignment");
}

void TestStatusUsesSelectedVault() {
  const auto db_path = MakeTempDbPath("selected-vault-status");
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::controller::KnowledgeVaultServiceRepository repository;
  auto record = BuildReadyServiceRecord();
  record.service_id = "kv_company_test";
  record.endpoint_host = "192.0.2.19";
  record.lineage_id = "lineage-test";
  record.head_event_hash = "hash-test";
  repository.UpsertService(db_path, record);
  naim::controller::KnowledgeVaultHttpService service(naim::test::kDefaultSettings.control);
  HttpRequest request;
  request.method = "GET";
  request.path = "/api/v1/knowledge-vault/status";
  request.query_params["service_id"] = record.service_id;
  const auto response = service.HandleRequest(db_path, naim::controller::RoutedRequest(request));
  Expect(response.has_value() && response->status_code == 200, "selected vault status failed");
  const auto body = nlohmann::json::parse(response->body);
  Expect(body.at("service_id") == record.service_id, "selected vault was replaced by default");
  request.query_params["service_id"] = "missing";
  const auto missing = service.HandleRequest(db_path, naim::controller::RoutedRequest(request));
  Expect(missing.has_value() && missing->status_code == 404, "unknown vault must return 404");
}

void TestStatusUsesApplyStateWhileApplyIsPending() {
  const std::string db_path = MakeTempDbPath("pending");
  SeedStorageHost(
      db_path,
      "store01",
      "192.0.2.81",
      "/srv/naim-storage");
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path,
      BuildServiceRecord());
  SeedApplyAssignment(db_path, naim::HostAssignmentStatus::Pending);

  const auto status =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.BuildStatus(
          db_path);
  Expect(status.value("status", std::string{}) == "starting", "status should remain starting");
  Expect(status.contains("apply_assignment"), "status should expose apply assignment");
  Expect(CountAssignments(db_path) == 1, "pending apply should not enqueue extra requests");
}

void TestStatusReportsApplyFailureWithoutExtraRequests() {
  const std::string db_path = MakeTempDbPath("failed");
  SeedStorageHost(
      db_path,
      "store01",
      "192.0.2.81",
      "/srv/naim-storage");
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path,
      BuildServiceRecord());
  SeedApplyAssignment(
      db_path,
      naim::HostAssignmentStatus::Failed,
      "failed to pull knowledge vault image");

  const auto status =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.BuildStatus(
          db_path);
  Expect(status.value("status", std::string{}) == "failed", "failed apply should surface failed");
  Expect(
      status.value("runtime_error", std::string{}).find("failed to pull") != std::string::npos,
      "failed apply should surface pull error");
  Expect(CountAssignments(db_path) == 1, "failed apply should not enqueue extra requests");
}

void TestReadyStatusUsesCacheWithoutExtraRequests() {
  const std::string db_path = MakeTempDbPath("ready");
  SeedStorageHost(
      db_path,
      "store01",
      "192.0.2.81",
      "/srv/naim-storage");
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path,
      BuildReadyServiceRecord());

  const auto status =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.BuildStatus(
          db_path);
  Expect(status.value("status", std::string{}) == "ready", "ready status should remain ready");
  Expect(
      status.value("schema_version", std::string{}) == "knowledge.v1",
      "ready status should include cached schema");
  Expect(
      status.value("transport", std::string{}) == "hostd-runtime-proxy",
      "loopback knowledge vault endpoint should expose hostd proxy transport");
  Expect(CountAssignments(db_path) == 0, "ready status should not enqueue requests");
}

void TestReadyStatusRefreshesIncompleteLineageMetadata() {
  const std::string db_path = MakeTempDbPath("ready-incomplete-lineage");
  auto record = BuildReadyServiceRecord();
  record.endpoint_host = "127.0.0.2";
  record.endpoint_port = 1;
  record.latest_event_sequence = 42;
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(db_path, record);

  const auto status =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.BuildStatus(
          db_path);
  Expect(
      status.contains("runtime_error"),
      "a non-empty Vault without lineage metadata should attempt a live refresh");
}

void TestReadyStatusExpiresAndFailsClosed() {
  const std::string db_path = MakeTempDbPath("ready-expired");
  auto record = BuildReadyServiceRecord();
  record.endpoint_host = "127.0.0.2";
  record.endpoint_port = 1;
  record.latest_event_sequence = 42;
  record.lineage_id = "lineage-a";
  record.head_event_hash = "head-a";
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(db_path, record);
  sqlite3* db = nullptr;
  Expect(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK, "failed to open expired status fixture");
  Expect(sqlite3_exec(db,
                      "UPDATE knowledge_vault_services SET updated_at='2020-01-01 00:00:00' "
                      "WHERE service_id='kv_default';",
                      nullptr, nullptr, nullptr) == SQLITE_OK,
         "failed to expire cached Knowledge Vault status");
  sqlite3_close(db);

  const auto status =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.BuildStatus(
          db_path);
  Expect(status.value("status", std::string{}) == "unavailable" &&
             status.contains("runtime_error"),
         "expired ready status must fail closed when the runtime is unreachable");
  const auto stored =
      naim::controller::KnowledgeVaultServiceRepository{}.LoadService(db_path, "kv_default");
  // The test has no token file of the service, as a local command. It did not
  // ask the runtime, so it must not store a status.
  Expect(stored.has_value() && stored->status == "ready",
         "a check that cannot run must not change the stored status");
}

// The vault of a stopped plane gets no probe: the end of the assignment gives
// the final status.
void TestApplyResultGivesTheFinalStatus() {
  const std::string db_path = MakeTempDbPath("apply-result");
  const naim::controller::KnowledgeVaultServiceRepository repository;
  auto record = BuildServiceRecord();
  record.status = "starting";
  repository.UpsertService(db_path, record);
  const naim::controller::KnowledgeVaultService service(naim::test::kDefaultSettings.control);
  naim::HostAssignment assignment;
  assignment.node_name = record.node_name;
  assignment.assignment_type = "knowledge-vault-apply";
  assignment.desired_state_json = R"({"service_id": "kv_default"})";
  const auto status_after = [&](naim::HostAssignmentStatus result) {
    service.RecordApplyResult(db_path, assignment, result, "no image");
    return repository.LoadService(db_path, "kv_default")->status;
  };
  Expect(status_after(naim::HostAssignmentStatus::Failed) == "unavailable",
         "a failed update must not stay in the status starting");
  Expect(repository.LoadService(db_path, "kv_default")->status_message == "no image",
         "the record must have the cause");
  assignment.node_name = "another-node";
  Expect(status_after(naim::HostAssignmentStatus::Applied) == "unavailable",
         "another node must not change the vault");
  assignment.node_name = record.node_name;
  Expect(status_after(naim::HostAssignmentStatus::Applied) == "ready",
         "a completed update must not stay in an intermediate status");
}

void TestStatusReportsUnavailableWhenHostdIsStale() {
  const std::string db_path = MakeTempDbPath("stale-status");
  SeedStorageHost(
      db_path,
      "store01",
      "192.0.2.81",
      "/srv/naim-storage",
      false);
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path,
      BuildReadyServiceRecord());
  SeedProxyAssignment(
      db_path,
      "runtime-http-proxy:knowledge-vault:kv_default:old-request");

  const auto status =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.BuildStatus(
          db_path);
  Expect(
      status.value("status", std::string{}) == "unavailable",
      "stale hostd should surface unavailable status instead of cached ready");
  Expect(
      status.value("superseded_proxy_assignments", 0) == 1,
      "stale status should supersede old knowledge vault proxy assignments");
  Expect(
      CountAssignmentsWithStatus(db_path, naim::HostAssignmentStatus::Pending) == 0,
      "stale status should leave no pending proxy assignments");
}

void TestProxyFailsFastWhenHostdIsStale() {
  const std::string db_path = MakeTempDbPath("stale-proxy");
  SeedStorageHost(
      db_path,
      "store01",
      "192.0.2.81",
      "/srv/naim-storage",
      false);
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path,
      BuildReadyServiceRecord());

  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/search";
  request.headers["Content-Type"] = "application/json";
  request.body = R"({"query":"alpha"})";

  const auto response =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
          .ProxyServiceRequest(db_path,
                               naim::controller::KnowledgeVaultRequestReader::From(request),
                               "/v1/search", 1)
          .runtime.AsAnswer();
  const auto payload = nlohmann::json::parse(response.body);
  Expect(response.status_code == 503, "stale hostd proxy should fail fast with 503");
  Expect(
      payload.value("code", std::string{}) == "knowledge_vault_hostd_unavailable",
      "stale hostd proxy should return actionable diagnostic code");
  Expect(CountAssignments(db_path) == 0, "stale hostd proxy should not enqueue assignments");
}

void TestProxyTimeoutSupersedesQueuedAssignment() {
  const std::string db_path = MakeTempDbPath("proxy-timeout-superseded");
  SeedStorageHost(
      db_path,
      "remote-storage",
      "10.0.0.12",
      "/srv/remote-storage");
  auto record = BuildReadyServiceRecord();
  record.node_name = "remote-storage";
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path,
      record);

  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/context";
  request.headers["Content-Type"] = "application/json";
  request.body = R"({"plane_id":"plane-a","query":"alpha"})";

  const auto response =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
          .ProxyServiceRequest(db_path,
                               naim::controller::KnowledgeVaultRequestReader::From(request),
                               "/v1/context", 1)
          .runtime.AsAnswer();
  Expect(response.status_code == 504,
         "an unclaimed remote proxy should return a bounded timeout");
  Expect(
      CountAssignmentsWithStatus(
          db_path, naim::HostAssignmentStatus::Superseded) == 1,
      "a timed out Knowledge Vault proxy must be superseded");
  Expect(
      CountAssignmentsWithStatus(
          db_path, naim::HostAssignmentStatus::Pending) == 0,
      "a timed out Knowledge Vault proxy must not remain pending");
}

naim::DesiredState BuildKnowledgePlaneState() {
  naim::DesiredState desired_state;
  desired_state.plane_name = "knowledge-plane";
  naim::KnowledgeSettings knowledge;
  knowledge.enabled = true;
  knowledge.selected_knowledge_ids = {"knowledge.alpha", "knowledge.beta"};
  desired_state.knowledge = knowledge;
  return desired_state;
}

naim::DesiredState BuildProtectedKnowledgePlaneState() {
  auto desired_state = BuildKnowledgePlaneState();
  desired_state.protected_plane = true;
  return desired_state;
}

void TestPlaneScopedContextRequestAddsPlaneAndSelectedKnowledge() {
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/planes/knowledge-plane/knowledge-vault/context";
  request.headers["Content-Type"] = "application/json";
  request.body = R"({"query":"what is known"})";

  auto desired_state = BuildKnowledgePlaneState();
  desired_state.knowledge->service_id = "kv_plane_test";
  const auto rewritten =
      naim::controller::KnowledgeVaultHttpService::BuildPlaneScopedRequest(
          naim::controller::RoutedRequest(request),
          desired_state,
          "knowledge-plane");
  const auto body = nlohmann::json::parse(rewritten.body);

  Expect(
      rewritten.path == "/api/v1/knowledge-vault/context",
      "plane context path should rewrite to canonical knowledge route");
  Expect(
      rewritten.query_params.at("service_id") == "kv_plane_test",
      "plane request must route through its configured knowledge service");
  Expect(
      body.value("plane_id", std::string{}) == "knowledge-plane",
      "plane context should include plane id");
  Expect(
      body.at("selected_knowledge_ids") ==
          nlohmann::json::array({"knowledge.alpha", "knowledge.beta"}),
      "plane context should default to desired selected knowledge ids");
  Expect(body.value("query", std::string{}) == "what is known", "request body should be preserved");
}

void TestMaintenanceSkipsMissingDefaultWithoutSelectingPlaneVault() {
  const auto db_path = MakeTempDbPath("maintenance-without-default");
  auto record = BuildServiceRecord();
  record.service_id = "kv_company";
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(db_path, record);
  const naim::controller::KnowledgeVaultService service(naim::test::kDefaultSettings.control);
  for (const auto& result : {service.RecalculationUsageIndexs(db_path),
                               service.CleanUnusageData(db_path)}) {
    const auto response = result.AsAnswer();
    Expect(response.status_code == 200, "optional default vault must not fail maintenance");
    Expect(nlohmann::json::parse(response.body).at("status") == "skipped",
           "maintenance must explicitly report that no default vault is configured");
  }
  Expect(CountAssignments(db_path) == 0, "maintenance must not clean a plane vault implicitly");
}

void TestMaintenanceReportsUnavailableConfiguredDefault() {
  const auto db_path = MakeTempDbPath("maintenance-stale-default");
  SeedStorageHost(db_path, "store01", "10.0.0.12", "/srv/naim-storage", false);
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path, BuildReadyServiceRecord());
  const naim::controller::KnowledgeVaultService service(naim::test::kDefaultSettings.control);
  for (const auto& result : {service.RecalculationUsageIndexs(db_path),
                               service.CleanUnusageData(db_path)}) {
    const auto response = result.AsAnswer();
    Expect(response.status_code == 503, "configured unavailable vault must remain an error");
    Expect(nlohmann::json::parse(response.body).at("code") == "knowledge_vault_hostd_unavailable",
           "maintenance must preserve the unavailable host diagnostic");
  }
  Expect(CountAssignments(db_path) == 0, "stale host must not receive maintenance assignments");
}

void TestPlaneScopedStatusUsesSelectedVault() {
  const auto db_path = MakeTempDbPath("selected-status");
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path, BuildServiceRecord());
  auto desired_state = BuildKnowledgePlaneState();
  desired_state.knowledge->service_id = "kv_selected";
  HttpRequest request;
  request.method = "GET";
  request.path = "/api/v1/planes/knowledge-plane/knowledge-vault/status";
  request.query_params["service_id"] = "kv_default";
  naim::controller::KnowledgeVaultHttpService http(naim::test::kDefaultSettings.control);
  const auto response = http.HandlePlaneRequest(
      db_path, naim::controller::RoutedRequest(request), desired_state,
      desired_state.plane_name);
  Expect(response.has_value() && response->status_code == 404,
         "selected vault status should have a response");
  const auto body = nlohmann::json::parse(response->body);
  Expect(body.at("service_id") == "kv_selected" && body.at("status") == "not_found",
         "plane status must not use the default vault or a caller-selected vault");
  Expect(CountAssignments(db_path) == 0,
         "a missing selected vault must not probe another vault");
}

void TestPlaneScopedMergeStatusShowsOnlyThePlane() {
  HttpRequest request;
  request.method = "GET";
  request.path = "/api/v1/planes/knowledge-plane/knowledge-vault/replica-merges/status";
  for (const std::string plane : {"", "other-plane"}) {
    if (!plane.empty()) {
      request.query_params["plane_id"] = plane;
    }
    const auto rewritten = naim::controller::KnowledgeVaultHttpService::BuildPlaneScopedRequest(
        naim::controller::RoutedRequest(request), BuildKnowledgePlaneState(), "knowledge-plane");
    Expect(rewritten.query_params.at("plane_id") == "knowledge-plane",
           "the merge status must be the status of the plane");
  }
}

void TestPlaneScopedGraphRequestDefaultsToSelectedKnowledge() {
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/planes/knowledge-plane/knowledge-vault/graph-neighborhood";
  request.headers["Content-Type"] = "application/json";
  request.body = R"({"depth":2})";

  const auto rewritten =
      naim::controller::KnowledgeVaultHttpService::BuildPlaneScopedRequest(
          naim::controller::RoutedRequest(request),
          BuildKnowledgePlaneState(),
          "knowledge-plane");
  const auto body = nlohmann::json::parse(rewritten.body);

  Expect(
      rewritten.path == "/api/v1/knowledge-vault/graph-neighborhood",
      "plane graph path should rewrite to canonical knowledge route");
  Expect(
      body.at("knowledge_ids") ==
          nlohmann::json::array({"knowledge.alpha", "knowledge.beta"}),
      "plane graph should default to selected knowledge ids");
  Expect(body.value("depth", 0) == 2, "graph request body should be preserved");
}

void TestPlaneScopedSearchRequestKeepsExplicitBody() {
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/planes/knowledge-plane/knowledge-vault/search";
  request.headers["Content-Type"] = "application/json";
  request.body = R"({"query":"alpha","limit":5})";

  const auto rewritten =
      naim::controller::KnowledgeVaultHttpService::BuildPlaneScopedRequest(
          naim::controller::RoutedRequest(request),
          BuildKnowledgePlaneState(),
          "knowledge-plane");
  const auto body = nlohmann::json::parse(rewritten.body);

  Expect(
      rewritten.path == "/api/v1/knowledge-vault/search",
      "plane search path should rewrite to canonical knowledge route");
  Expect(
      body.value("plane_id", std::string{}) == "knowledge-plane",
      "plane search should include plane id");
  Expect(body.value("query", std::string{}) == "alpha", "search query should be preserved");
  Expect(body.value("limit", 0) == 5, "search limit should be preserved");
  Expect(!body.contains("selected_knowledge_ids"), "search should not force selected ids");
}

void TestPlaneScopedMutationRequestsCarryProtectedPlane() {
  HttpRequest block_request;
  block_request.method = "POST";
  block_request.path = "/api/v1/planes/knowledge-plane/knowledge-vault/blocks";
  block_request.headers["Content-Type"] = "application/json";
  block_request.body = R"({"block_id":"blk-test","title":"test"})";

  const auto rewritten_block =
      naim::controller::KnowledgeVaultHttpService::BuildPlaneScopedRequest(
          naim::controller::RoutedRequest(block_request),
          BuildProtectedKnowledgePlaneState(),
          "knowledge-plane");
  const auto block_body = nlohmann::json::parse(rewritten_block.body);

  Expect(
      rewritten_block.path == "/api/v1/knowledge-vault/blocks",
      "plane block mutation path should rewrite to canonical knowledge route");
  Expect(
      block_body.value("plane_id", std::string{}) == "knowledge-plane",
      "plane block mutation should include plane id");
  Expect(
      block_body.value("protected_plane", false),
      "protected plane block mutation should carry protected_plane flag");
  Expect(
      block_body.value("block_id", std::string{}) == "blk-test",
      "block mutation body should be preserved");

  HttpRequest log_segments_request;
  log_segments_request.method = "POST";
  log_segments_request.path =
      "/api/v1/planes/knowledge-plane/knowledge-vault/log-segments";
  log_segments_request.headers["Content-Type"] = "application/json";
  log_segments_request.body =
      R"({"segments":[{"id":"seg-test","agent_id":"agent-test","source":"journald","events":[]}]})";

  const auto rewritten_log_segments =
      naim::controller::KnowledgeVaultHttpService::BuildPlaneScopedRequest(
          naim::controller::RoutedRequest(log_segments_request),
          BuildProtectedKnowledgePlaneState(),
          "knowledge-plane");
  const auto log_segments_body = nlohmann::json::parse(rewritten_log_segments.body);

  Expect(
      rewritten_log_segments.path == "/api/v1/knowledge-vault/log-segments",
      "plane log segment path should rewrite to canonical knowledge route");
  Expect(
      log_segments_body.value("plane_id", std::string{}) == "knowledge-plane",
      "plane log segment mutation should include plane id");
  Expect(
      log_segments_body.value("protected_plane", false),
      "protected plane log segment mutation should carry protected_plane flag");

  HttpRequest relation_request;
  relation_request.method = "POST";
  relation_request.path = "/api/v1/planes/knowledge-plane/knowledge-vault/relations";
  relation_request.headers["Content-Type"] = "application/json";
  relation_request.body = R"({"relation_id":"rel-test","from_block_id":"blk-a"})";

  const auto rewritten_relation =
      naim::controller::KnowledgeVaultHttpService::BuildPlaneScopedRequest(
          naim::controller::RoutedRequest(relation_request),
          BuildProtectedKnowledgePlaneState(),
          "knowledge-plane");
  const auto relation_body = nlohmann::json::parse(rewritten_relation.body);

  Expect(
      rewritten_relation.path == "/api/v1/knowledge-vault/relations",
      "plane relation mutation path should rewrite to canonical knowledge route");
  Expect(
      relation_body.value("plane_id", std::string{}) == "knowledge-plane",
      "plane relation mutation should include plane id");
  Expect(
      relation_body.value("protected_plane", false),
      "protected plane relation mutation should carry protected_plane flag");

  HttpRequest overlay_request;
  overlay_request.method = "POST";
  overlay_request.path = "/api/v1/planes/knowledge-plane/knowledge-vault/overlays";
  overlay_request.headers["Content-Type"] = "application/json";
  overlay_request.body = R"({"capsule_id":"cap-test","change_type":"claim_add"})";

  const auto rewritten_overlay =
      naim::controller::KnowledgeVaultHttpService::BuildPlaneScopedRequest(
          naim::controller::RoutedRequest(overlay_request),
          BuildProtectedKnowledgePlaneState(),
          "knowledge-plane");
  const auto overlay_body = nlohmann::json::parse(rewritten_overlay.body);

  Expect(
      rewritten_overlay.path == "/api/v1/knowledge-vault/overlays",
      "plane overlay path should rewrite to canonical knowledge route");
  Expect(
      overlay_body.value("plane_id", std::string{}) == "knowledge-plane",
      "plane overlay should include plane id");
  Expect(
      overlay_body.value("protected_plane", false),
      "protected plane overlay should carry protected_plane flag");

  HttpRequest merge_request;
  merge_request.method = "POST";
  merge_request.path =
      "/api/v1/planes/knowledge-plane/knowledge-vault/replica-merges/trigger";
  merge_request.headers["Content-Type"] = "application/json";
  merge_request.body = R"({"capsule_id":"cap-test"})";

  const auto rewritten_merge =
      naim::controller::KnowledgeVaultHttpService::BuildPlaneScopedRequest(
          naim::controller::RoutedRequest(merge_request),
          BuildProtectedKnowledgePlaneState(),
          "knowledge-plane");
  const auto merge_body = nlohmann::json::parse(rewritten_merge.body);

  Expect(
      rewritten_merge.path == "/api/v1/knowledge-vault/replica-merges/trigger",
      "plane replica-merge path should rewrite to canonical knowledge route");
  Expect(
      merge_body.value("plane_id", std::string{}) == "knowledge-plane",
      "plane replica merge should include plane id");
  Expect(
      merge_body.value("protected_plane", false),
      "protected plane replica merge should carry protected_plane flag");
}

void TestPlaneScopedDeleteRequestsCarryProtectedPlane() {
  HttpRequest delete_request;
  delete_request.method = "DELETE";
  delete_request.path = "/api/v1/planes/knowledge-plane/knowledge-vault/blocks/blk-test";
  delete_request.headers["Content-Type"] = "application/json";
  delete_request.body = R"({"reason":"operator cleanup"})";

  const auto rewritten =
      naim::controller::KnowledgeVaultHttpService::BuildPlaneScopedRequest(
          naim::controller::RoutedRequest(delete_request),
          BuildProtectedKnowledgePlaneState(),
          "knowledge-plane");
  const auto body = nlohmann::json::parse(rewritten.body);

  Expect(
      rewritten.path == "/api/v1/knowledge-vault/blocks/blk-test",
      "plane delete path should rewrite to canonical knowledge route");
  Expect(
      body.value("plane_id", std::string{}) == "knowledge-plane",
      "plane delete should include plane id");
  Expect(
      body.value("protected_plane", false),
      "protected plane delete should carry protected_plane flag");
  Expect(
      body.value("reason", std::string{}) == "operator cleanup",
      "delete reason should be preserved");
}

void TestPlaneScopedClientSyncRequestAddsPlane() {
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/planes/knowledge-plane/knowledge-vault/client-sync/export";
  request.headers["Content-Type"] = "application/json";
  request.body = R"({"include_blocks":true})";

  const auto rewritten =
      naim::controller::KnowledgeVaultHttpService::BuildPlaneScopedRequest(
          naim::controller::RoutedRequest(request),
          BuildKnowledgePlaneState(),
          "knowledge-plane");
  const auto body = nlohmann::json::parse(rewritten.body);

  Expect(
      rewritten.path == "/api/v1/knowledge-vault/client-sync/export",
      "plane client sync path should rewrite to canonical knowledge route");
  Expect(
      body.value("plane_id", std::string{}) == "knowledge-plane",
      "plane client sync should include plane id");
  Expect(body.value("include_blocks", false), "client sync request body should be preserved");
}

void TestProxyRejectsUnknownSelectedService() {
  const std::string db_path = MakeTempDbPath("selected-service");
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(
      db_path,
      BuildReadyServiceRecord());
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/search";
  request.query_params["service_id"] = "kv_missing";
  request.headers["Content-Type"] = "application/json";
  request.body = R"({"query":"probe"})";
  const auto response =
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
          .ProxyServiceRequest(db_path,
                               naim::controller::KnowledgeVaultRequestReader::From(request),
                               "/v1/search", 1)
          .runtime.AsAnswer();
  const auto payload = nlohmann::json::parse(response.body);
  Expect(response.status_code == 404, "unknown selected knowledge service must fail closed");
  Expect(
      payload.value("service_id", std::string{}) == "kv_missing",
      "knowledge proxy must report the selected service instead of silently using kv_default");
}

void TestElectionChoosesNewestVerifiedLineageCandidate() {
  const std::string db_path = MakeTempDbPath("elect-newest");
  SeedStorageHost(db_path, "store01", "10.0.0.1", "/srv/store01");
  SeedStorageHost(db_path, "storage2", "10.0.0.2", "/srv/storage2");
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/elect";
  request.body = nlohmann::json{
      {"service_id", "kv_default"},
      {"candidates",
       nlohmann::json::array({
           {{"node_name", "store01"},
            {"status", "ready"},
            {"lineage_id", "kvln-test"},
            {"latest_event_sequence", 4},
            {"head_event_hash", "hash-4"}},
           {{"node_name", "storage2"},
            {"status", "ready"},
            {"lineage_id", "kvln-test"},
            {"latest_event_sequence", 8},
            {"head_event_hash", "hash-8"},
            {"checkpoint_hashes", {{"4", "hash-4"}}}},
       })},
  }.dump();
  const auto response = ToResponse(
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.ElectService(
          db_path, Body(request)));
  Expect(response.status_code == 202, "verified election should queue selected candidate");
  const auto payload = nlohmann::json::parse(response.body);
  Expect(payload.value("node_name", "") == "storage2" &&
             payload.value("selected_node", "") == "storage2" &&
             payload.value("lineage_id", "") == "kvln-test" &&
             payload.value("latest_event_sequence", 0) == 8,
         "election should choose the newest verified candidate");
  const auto record =
      naim::controller::KnowledgeVaultServiceRepository{}.LoadService(db_path, "kv_default");
  Expect(record.has_value() && record->lineage_id == "kvln-test" &&
             record->latest_event_sequence == 8 && record->placement_generation == 1,
         "elected lineage metadata should be persisted with placement generation");
}

void TestElectionKeepsExistingPrivateRoute() {
  const auto db_path = MakeTempDbPath("elect-existing-route");
  SeedStorageHost(db_path, "store01", "10.102.0.4", "/srv/store01");
  auto existing = BuildReadyServiceRecord();
  existing.service_id = "kv_sentinel";
  existing.endpoint_host = "10.102.0.4";
  existing.endpoint_port = 18202;
  existing.lineage_id = "kvln-sentinel";
  existing.head_event_hash = "hash-8";
  existing.latest_event_sequence = 8;
  existing.placement_generation = 2;
  existing.desired_state_json =
      R"({"additional_endpoint_hosts":["10.101.23.2"]})";
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(db_path, existing);

  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/elect";
  request.body = nlohmann::json{
      {"service_id", "kv_sentinel"},
      {"candidates", nlohmann::json::array({
                         {{"node_name", "store01"},
                          {"status", "ready"},
                          {"lineage_id", "kvln-sentinel"},
                          {"latest_event_sequence", 8},
                          {"head_event_hash", "hash-8"}},
                     })},
  }.dump();
  const auto response = ToResponse(
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.ElectService(
          db_path, Body(request)));
  Expect(response.status_code == 202, "existing Vault election should queue an assignment");
  const auto record =
      naim::controller::KnowledgeVaultServiceRepository{}.LoadService(db_path, "kv_sentinel");
  Expect(record.has_value() && record->endpoint_host == "10.102.0.4" &&
             record->endpoint_port == 18202,
         "reelection must retain the existing private endpoint and port");
  const auto desired = nlohmann::json::parse(record->desired_state_json);
  Expect(desired.at("additional_endpoint_hosts") ==
             nlohmann::json::array({"10.101.23.2"}),
         "reelection must retain the direct WireGuard listener");
}

void TestElectionRejectsSplitBrain() {
  const std::string db_path = MakeTempDbPath("elect-split-brain");
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/elect";
  request.body = nlohmann::json{
      {"service_id", "kv_default"},
      {"candidates",
       nlohmann::json::array({
           {{"node_name", "store01"}, {"status", "ready"},
            {"lineage_id", "lineage-a"}, {"latest_event_sequence", 9},
            {"head_event_hash", "hash-a"}},
           {{"node_name", "storage2"}, {"status", "ready"},
            {"lineage_id", "lineage-b"}, {"latest_event_sequence", 10},
            {"head_event_hash", "hash-b"}},
       })},
  }.dump();
  const auto response = ToResponse(
      naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}.ElectService(
          db_path, Body(request)));
  Expect(response.status_code == 409, "different lineages must not be selected automatically");
  Expect(nlohmann::json::parse(response.body).value("status", "") == "selection_required",
         "split brain should require explicit operator selection");
}

void TestAttachExternalVaultRejectsLoopbackRoute() {
  const std::string db_path = MakeTempDbPath("attach-federated");
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/attach";
  request.body = R"({"service_id":"kv_default","endpoint_host":"127.0.0.1","port":18200})";
  const auto response =
      ToResponse(naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
                     .AttachExternalService(db_path, Body(request)));
  Expect(response.status_code == 400,
         "external Knowledge Vault attachment must not bypass hostd through loopback");
  Expect(!naim::controller::KnowledgeVaultServiceRepository{}
              .LoadService(db_path, "kv_default")
              .has_value(),
         "invalid federated route must not alter placement");
}

void TestAttachCannotReplaceReadOnlyArchive() {
  const auto db_path = MakeTempDbPath("attach-read-only-archive");
  auto archive = BuildServiceRecord();
  archive.service_id = "kv_sentinel_history";
  archive.desired_state_json = R"({"read_only":true})";
  naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(db_path, archive);
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/knowledge-vault/attach";
  request.body = R"({"service_id":"kv_sentinel_history","endpoint_host":"10.102.0.4","port":18201})";
  const auto response =
      ToResponse(naim::controller::KnowledgeVaultService{naim::test::kDefaultSettings.control}
                     .AttachExternalService(db_path, Body(request)));
  Expect(response.status_code == 409,
         "external attachment must not turn an archive service into a writable service");
}

void TestRepositoryWaitsForConcurrentWriter() {
  const std::string db_path = MakeTempDbPath("repository-busy-timeout");
  const naim::controller::KnowledgeVaultServiceRepository repository;
  repository.UpsertService(db_path, BuildServiceRecord());

  sqlite3* raw_writer = nullptr;
  Expect(sqlite3_open(db_path.c_str(), &raw_writer) == SQLITE_OK,
         "failed to open concurrent test writer");
  const auto close_writer = [](sqlite3* db) {
    if (db != nullptr) {
      sqlite3_close(db);
    }
  };
  std::unique_ptr<sqlite3, decltype(close_writer)> writer(raw_writer, close_writer);
  Expect(sqlite3_exec(writer.get(), "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK,
         "failed to acquire concurrent test writer lock");

  int commit_result = SQLITE_ERROR;
  std::jthread release_writer([&]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    commit_result = sqlite3_exec(writer.get(), "COMMIT", nullptr, nullptr, nullptr);
  });
  repository.UpdateServiceStatus(
      db_path,
      "kv_default",
      nlohmann::json{{"status", "ready"}, {"schema_version", "knowledge.v1"}});
  release_writer.join();

  Expect(commit_result == SQLITE_OK, "failed to release concurrent test writer lock");
  const auto record = repository.LoadService(db_path, "kv_default");
  Expect(record.has_value() && record->status == "ready",
         "Knowledge Vault repository should wait for a concurrent SQLite writer");
}

}  // namespace

void TestOwnerRequestNamesOnlyTypedProtectedScopes() {
  HttpRequest public_request;
  public_request.method = "POST";
  public_request.headers["Content-Type"] = "application/json";
  // A public header with the same name never reaches the runtime.
  public_request.headers[std::string(naim::knowledge::kProtectedScopesHeader)] =
      R"(["owner:forged"])";
  public_request.body = R"({"query":"alpha","owner_scope":"owner:abc"})";
  const auto request = naim::controller::KnowledgeVaultRequestReader::From(public_request);
  using Service = naim::controller::KnowledgeVaultService;
  const auto generic = Service::RuntimeHeaders(request, "/v1/search", nullptr, nullptr, nullptr);
  Expect(generic.size() == 1 && generic.contains("Content-Type"),
         "a generic proxy request forwards no public header and names no protected scope");
  const std::vector<std::string> admitted{"owner:abc", "company"};
  const auto owner = Service::RuntimeHeaders(request, "/v1/search", nullptr, nullptr, &admitted);
  const auto header = owner.find(std::string(naim::knowledge::kProtectedScopesHeader));
  Expect(header != owner.end() && header->second == R"(["owner:abc"])",
         "an owner request names only its typed protected scopes");
  const std::vector<std::string> none{"company"};
  Expect(!Service::RuntimeHeaders(request, "/v1/search", nullptr, nullptr, &none)
              .contains(std::string(naim::knowledge::kProtectedScopesHeader)),
         "an owner request without a protected scope sends no header");
  const std::string trace_header = "x-naim-knowledge-retrieval-trace";
  public_request.headers[trace_header] = R"({"trace_id":"forged"})";
  const auto retrieval = naim::controller::KnowledgeVaultRequestReader::From(public_request);
  Expect(!Service::RuntimeHeaders(retrieval, "/v1/context", nullptr, nullptr, nullptr)
              .contains(trace_header),
         "a public retrieval trace never reaches the runtime");
  naim::knowledge::KnowledgeRetrievalTrace trace;
  trace.trace_id = "trace-1";
  trace.plane_id = "plane-a";
  const auto traced = Service::RuntimeHeaders(retrieval, "/v1/context", nullptr, &trace, nullptr);
  const auto sent = nlohmann::json::parse(traced.at(trace_header));
  Expect(traced.at("Content-Type") == "application/json" && sent.at("trace_id") == "trace-1" &&
             sent.at("plane_id") == "plane-a" && sent.at("origin") == "model_retrieval",
         "a retrieval request sends only its typed trace");
  std::cout << "ok: knowledge-vault-owner-request-header" << '\n';
}

void TestRequestReaderTakesOnlyListedValues() {
  HttpRequest public_request;
  public_request.method = "GET";
  public_request.headers["Content-Type"] = "application/json";
  public_request.body = "{}";
  public_request.query_params = {{"service_id", "kv_one"}, {"term", "a&b"}, {"plane_id", "alpha"},
                                 {"checkpoint_sequence", "7"}, {"status", "ready"},
                                 {"selected_knowledge_ids", "a,b"}, {"owner_scope", "owner:x"}};
  const auto request = naim::controller::KnowledgeVaultRequestReader::From(public_request);
  Expect(request.method == "GET" && request.service_id == "kv_one" &&
             request.content_type == "application/json" && request.body == "{}",
         "the reader must take the method, service, content type and body");
  Expect(request.query.Encoded() ==
             "?checkpoint_sequence=7&plane_id=alpha&selected_knowledge_ids=a%2Cb&status=ready"
             "&term=a%26b",
         "only the query parameters that the runtime reads go to the runtime");
  Expect(naim::controller::KnowledgeRuntimeQuery().Encoded().empty(),
         "a request without parameters has no query");
  std::cout << "ok: knowledge-vault-request-reader" << '\n';
}

void TestGuardProtectedKnowledge() {
  using Service = naim::controller::KnowledgeVaultHttpService;
  const auto guard = [](const std::string& method, const std::string& path,
                        const nlohmann::json& body) {
    HttpRequest request;
    request.method = method;
    request.path = path;
    if (!body.is_null()) request.body = body.dump();
    const auto refused = Service::GuardProtectedKnowledge(
        Service::ServicePath(naim::controller::RoutedRequest(request)), &request);
    return std::make_pair(refused.has_value() ? refused->status_code : 0, request);
  };
  for (const auto* path :
       {"/api/v1/knowledge-vault/blocks/skill-data-0123-4567",
        "/api/v1/knowledge-vault/blocks/subject-memory-abc",
        "/api/v1/knowledge-vault/blocks/skill-data-0123/neighbors",
        "/api/v1/knowledge-vault/heads/subject-memory-abc",
        "/api/v1/planes/plane-a/knowledge-vault/blocks/skill-data-0123"}) {
    for (const auto* method : {"GET", "PUT", "DELETE"}) {
      Expect(guard(method, path, nullptr).first == 403,
             std::string(method) + " " + path + " must be refused");
    }
  }
  Expect(guard("GET", "/api/v1/knowledge-vault/blocks/public-1", nullptr).first == 0,
         "an ordinary block stays readable");
  const auto stripped = guard("POST", "/api/v1/knowledge-vault/search",
                              {{"query", "alpha"}, {"owner_scope", "owner:abc"},
                               {"scope_id", "company"}});
  const auto stripped_body = nlohmann::json::parse(stripped.second.body);
  Expect(stripped.first == 0 && !stripped_body.contains("owner_scope") &&
             stripped_body.at("scope_id") == "company",
         "a client owner scope is removed and a company scope stays");
  for (const auto& body : nlohmann::json::array(
           {{{"query", "x"}, {"scope_ids", nlohmann::json::array({"company", "owner:abc"})}},
            {{"query", "x"}, {"scope_id", "external_subject:svc:alice"}},
            {{"block_id", "skill-data-0123"}, {"body", "x"}},
            {{"block_id", "new"}, {"knowledge_id", "subject-memory-1"}},
            {{"block_id", "new"}, {"scope_ids", nlohmann::json::array({"owner:abc"})}},
            {{"relation_id", "r"}, {"from_block_id", "a"}, {"to_block_id", "skill-data-1"}},
            {{"block_ids", nlohmann::json::array({"a", "subject-memory-2"})}},
            {{"block_id_prefix", "skill"}},
            {{"block_id_prefix", "skill-data-0123"}},
            {{"center_ids", nlohmann::json::array({"skill-data-9"})}}})) {
    Expect(guard("POST", "/api/v1/planes/plane-a/knowledge-vault/search", body).first == 403,
           "a protected scope or a private id must be refused: " + body.dump());
  }
  Expect(guard("POST", "/api/v1/knowledge-vault/blocks/purge-prefix",
               {{"block_id_prefix", "notes-"}})
                 .first == 0,
         "an ordinary purge prefix stays open");
  std::cout << "ok: knowledge-vault-guard-protected-knowledge" << '\n';
}

void TestUnregisterRefusesVaultDependencies() {
  using naim::controller::KnowledgeVaultService;
  using naim::controller::KnowledgeVaultServiceRepository;
  using naim::controller::ServiceOutcome;
  const KnowledgeVaultService service(naim::test::kDefaultSettings.control);
  const KnowledgeVaultServiceRepository repository;
  const auto check = [&](const char* error, const auto& seed) {
    const auto db_path = MakeTempDbPath(error);
    auto record = BuildReadyServiceRecord();
    record.service_id = "kv_candidate";
    record.desired_state_json = R"({"placement_mode":"external"})";
    repository.UpsertService(db_path, record);
    seed(db_path, record);
    const auto before = repository.LoadService(db_path, record.service_id);
    Expect(before.has_value(), "expected seeded vault registration");
    const auto preview = service.Unregister(db_path,
        {{"service_id", record.service_id}, {"confirm", false}});
    const auto confirmed = service.Unregister(db_path,
        {{"service_id", record.service_id}, {"confirm", true}, {"expected_node_name", record.node_name},
         {"expected_updated_at", before->updated_at}});
    Expect(preview.outcome == ServiceOutcome::Conflict && preview.payload.at("error") == error,
           "preview must refuse " + std::string(error));
    Expect(confirmed.outcome == ServiceOutcome::Conflict && confirmed.payload.at("error") == error,
           "confirmation must refuse " + std::string(error));
    const auto after = repository.LoadService(db_path, record.service_id);
    Expect(after.has_value() && after->updated_at == before->updated_at,
           "refusal must keep the original registration");
  };

  check("knowledge_vault_not_external", [&](const auto& db, auto record) {
    record.desired_state_json = R"({"placement_mode":"managed"})";
    repository.UpsertService(db, record);
  });
  check("knowledge_vault_not_external", [&](const auto& db, auto record) {
    record.desired_state_json = R"({"placement_mode":"external","read_only":true})";
    repository.UpsertService(db, record);
  });
  check("knowledge_vault_has_recorded_events", [&](const auto& db, auto record) {
    record.latest_event_sequence = 1;
    repository.UpsertService(db, record);
  });
  check("knowledge_vault_host_registered", [](const auto& db, const auto& record) {
    SeedStorageHost(db, record.node_name, "10.0.0.1", "/naim/storage", false);
  });
  check("knowledge_vault_has_candidates", [&](const auto& db, const auto& record) {
    repository.UpsertCandidate(db, record.service_id, "other-node", nlohmann::json::object());
  });
  check("knowledge_vault_has_merge_schedules", [](const auto& db, const auto& record) {
    sqlite3* raw = nullptr;
    const auto rc = sqlite3_open_v2(db.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, &sqlite3_close);
    Expect(rc == SQLITE_OK, "expected open controller database");
    naim::SqliteStatement schedule(connection.get(),
        "INSERT INTO knowledge_replica_merge_schedules(plane_id, capsule_id, service_id) "
        "VALUES ('merge-plane', 'merge-capsule', ?1);");
    schedule.BindText(1, record.service_id);
    schedule.StepDone();
  });
  check("knowledge_vault_has_plane_references", [](const auto& db, const auto& record) {
    auto state = BuildKnowledgePlaneState();
    state.knowledge->service_id = record.service_id;
    naim::ControllerStore store(db);
    store.Initialize();
    store.ReplaceDesiredState(state);
  });
  // The v2 serializer omits disabled knowledge. Seed an explicit stored
  // reference to check that old or imported planes are protected as well.
  check("knowledge_vault_has_plane_references", [](const auto& db, const auto& record) {
    naim::ControllerStore store(db);
    store.Initialize();
    store.ReplaceDesiredState(BuildKnowledgePlaneState());
    sqlite3* raw = nullptr;
    const auto rc = sqlite3_open_v2(db.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, &sqlite3_close);
    Expect(rc == SQLITE_OK, "expected open controller database");
    naim::SqliteStatement bind(connection.get(),
        "UPDATE planes SET desired_state_json = json_set(desired_state_json, "
        "'$.knowledge.enabled', json('false'), '$.knowledge.service_id', ?1) "
        "WHERE name = 'knowledge-plane';");
    naim::SqliteStatement clear(connection.get(),
        "UPDATE planes SET desired_state_json = '' WHERE name = 'knowledge-plane';");
    clear.StepDone();
    const auto preview = naim::controller::KnowledgeVaultService(
        naim::test::kDefaultSettings.control).Unregister(db,
            {{"service_id", record.service_id}, {"confirm", false}});
    Expect(preview.outcome == ServiceOutcome::Ok,
           "an empty plane configuration has no service reference");
    store.ReplaceDesiredState(BuildKnowledgePlaneState());
    bind.BindText(1, record.service_id);
    bind.StepDone();
  });
  check("knowledge_vault_has_open_assignments", [](const auto& db, const auto& record) {
    naim::ControllerStore store(db);
    store.Initialize();
    naim::HostAssignment assignment;
    assignment.node_name = "other-node";
    assignment.plane_name = "runtime-http-proxy:knowledge-vault:" + record.service_id + ":request-1";
    assignment.assignment_type = "runtime-http-proxy";
    assignment.desired_state_json = "{}";
    assignment.status = naim::HostAssignmentStatus::Held;
    store.EnqueueHostAssignments({assignment}, "test");
  });

  const auto db_path = MakeTempDbPath("unregister-default");
  repository.UpsertService(db_path, BuildReadyServiceRecord());
  const auto implicit_default = service.Unregister(db_path,
      {{"service_id", "kv_default"}, {"confirm", false}});
  Expect(implicit_default.outcome == ServiceOutcome::Conflict &&
         implicit_default.payload.at("error") == "knowledge_vault_default_service",
         "the implicit default service must be protected");
  const auto embedded_nul = service.Unregister(db_path,
      {{"service_id", std::string("kv_default\0extra", 16)}, {"confirm", false}});
  Expect(embedded_nul.outcome == ServiceOutcome::InvalidRequest,
         "an embedded null byte must not truncate the service identifier");
}

int knowledge_vault_service_tests() {
  for (const auto* endpoint : {"graph-overview", "graph-neighborhood", "graph-activity"}) {
    HttpRequest read;
    read.method = "POST";
    read.path = std::string("/api/v1/planes/knowledge-plane/knowledge-vault/") + endpoint;
    Expect(naim::controller::KnowledgeVaultHttpService::IsReadOnlyRequest(
                 naim::controller::RoutedRequest(read)),
           "graph queries must be classified as reads");
  }

  for (const auto* prefix : {"/api/v1/knowledge-vault/",
                            "/api/v1/planes/company/knowledge-vault/"}) {
    for (const auto* route : {"search", "context", "query-route"}) {
      HttpRequest request;
      request.method = "POST";
      request.path = std::string(prefix) + route;
      Expect(naim::controller::KnowledgeVaultHttpService::IsReadOnlyRequest(
                 naim::controller::RoutedRequest(request)),
             "knowledge query POST must not require write access");
      request.method = "DELETE";
      Expect(!naim::controller::KnowledgeVaultHttpService::IsReadOnlyRequest(
                 naim::controller::RoutedRequest(request)),
             "query name must not authorize a destructive HTTP method");
    }
    for (const auto* route : {"blocks", "blocks/purge-prefix", "source-ingest", "repair",
                              "search/extra", "blocks/search", "unknown"}) {
      HttpRequest request;
      request.method = "POST";
      request.path = std::string(prefix) + route;
      Expect(!naim::controller::KnowledgeVaultHttpService::IsReadOnlyRequest(
                 naim::controller::RoutedRequest(request)),
             "mutation and unknown routes must retain write checks");
    }
  }
  TestApplyUsesLoopbackEndpointByDefault();
  TestApplyPrivateEndpointHosts();
  TestApplyKeepsPinnedImage();
  TestReadOnlyArchiveRequiresLoopback();
  TestApplyRejectsUnverifiedRelocation();
  TestStaleStatusCannotRewritePlacement();
  TestEnsureServiceForKnowledgeDesiredState();
  TestEnsureServiceReportsMissingStorageWithoutThrowing();
  TestEnsureServiceIgnoresExpiredStorageHost();
  TestEnsureServiceRequiresStorageRole();
  TestEnsureServiceUsesStorageEnabledWorker();
  TestEnsureServiceKeepsUnavailableStorageOwner();
  TestStatusUsesSelectedVault();
  TestStatusUsesApplyStateWhileApplyIsPending();
  TestStatusReportsApplyFailureWithoutExtraRequests();
  TestReadyStatusUsesCacheWithoutExtraRequests();
  TestReadyStatusRefreshesIncompleteLineageMetadata();
  TestReadyStatusExpiresAndFailsClosed();
  TestApplyResultGivesTheFinalStatus();
  TestStatusReportsUnavailableWhenHostdIsStale();
  TestProxyFailsFastWhenHostdIsStale();
  TestProxyTimeoutSupersedesQueuedAssignment();
  TestOwnerRequestNamesOnlyTypedProtectedScopes();
  TestRequestReaderTakesOnlyListedValues();
  TestGuardProtectedKnowledge();
  TestPlaneScopedContextRequestAddsPlaneAndSelectedKnowledge();
  TestMaintenanceSkipsMissingDefaultWithoutSelectingPlaneVault();
  TestMaintenanceReportsUnavailableConfiguredDefault();
  TestPlaneScopedStatusUsesSelectedVault();
  TestPlaneScopedMergeStatusShowsOnlyThePlane();
  TestPlaneScopedGraphRequestDefaultsToSelectedKnowledge();
  TestPlaneScopedSearchRequestKeepsExplicitBody();
  TestPlaneScopedMutationRequestsCarryProtectedPlane();
  TestPlaneScopedDeleteRequestsCarryProtectedPlane();
  TestPlaneScopedClientSyncRequestAddsPlane();
  TestProxyRejectsUnknownSelectedService();
  TestElectionChoosesNewestVerifiedLineageCandidate();
  TestElectionKeepsExistingPrivateRoute();
  TestElectionRejectsSplitBrain();
  TestAttachExternalVaultRejectsLoopbackRoute();
  TestAttachCannotReplaceReadOnlyArchive();
  TestUnregisterRefusesVaultDependencies();
  TestRepositoryWaitsForConcurrentWriter();
  return 0;
}
