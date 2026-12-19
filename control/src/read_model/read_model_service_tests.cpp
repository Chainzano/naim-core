#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_runtime_support_service.h"
#include "naim/control/read_model/read_model_service.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace fs = std::filesystem;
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
    fs::temp_directory_path() / ("naim-read-model-tests-" + std::to_string(suffix)) / test_name;
  std::error_code error;
  fs::remove_all(root, error);
  fs::create_directories(root);
  return (root / "controller.sqlite").string();
}

naim::DesiredState BuildMixedObservedState() {
  naim::DesiredState state;
  state.plane_name = "";

  naim::NodeInventory node;
  node.name = "local-hostd";
  node.gpu_devices = {"0", "1", "2"};
  state.nodes.push_back(node);

  state.disks.push_back(naim::DiskSpec{
    "lt-shared",
    naim::DiskKind::PlaneShared,
    "lt-cypher-ai",
    "lt-cypher-ai",
    "local-hostd",
    "/lt/shared",
    "/naim/shared",
    100,
  });
  state.disks.push_back(naim::DiskSpec{
    "maglev-shared",
    naim::DiskKind::PlaneShared,
    "maglev",
    "maglev",
    "local-hostd",
    "/maglev/shared",
    "/naim/shared",
    100,
  });

  const auto push_instance =
    [&](const std::string& name,
        naim::InstanceRole role,
        const std::string& plane_name,
        const std::optional<std::string>& gpu_device) {
      naim::InstanceSpec instance;
      instance.name = name;
      instance.role = role;
      instance.plane_name = plane_name;
      instance.node_name = "local-hostd";
      instance.image = "naim/runtime:dev";
      instance.command = "sleep infinity";
      instance.gpu_device = gpu_device;
      state.instances.push_back(std::move(instance));
    };

  push_instance("infer-lt-cypher-ai", naim::InstanceRole::Infer, "lt-cypher-ai", std::nullopt);
  push_instance("worker-lt-cypher-ai", naim::InstanceRole::Worker, "lt-cypher-ai", "0");
  push_instance("app-lt-cypher-ai", naim::InstanceRole::App, "lt-cypher-ai", std::nullopt);
  push_instance("infer-maglev", naim::InstanceRole::Infer, "maglev", std::nullopt);
  push_instance("worker-maglev-a", naim::InstanceRole::Worker, "maglev", "1");
  push_instance("worker-maglev-b", naim::InstanceRole::Worker, "maglev", "2");
  push_instance("app-maglev", naim::InstanceRole::App, "maglev", std::nullopt);
  push_instance("skills-maglev", naim::InstanceRole::Skills, "maglev", std::nullopt);
  push_instance("webgateway-maglev", naim::InstanceRole::Browsing, "maglev", std::nullopt);

  const auto make_worker_member =
    [](const std::string& name,
       const std::string& infer_instance_name,
       const std::string& gpu_device) {
      naim::WorkerGroupMemberSpec member;
      member.name = name;
      member.infer_instance_name = infer_instance_name;
      member.node_name = "local-hostd";
      member.gpu_device = gpu_device;
      return member;
    };
  const auto make_runtime_gpu_node =
    [](const std::string& name, const std::string& gpu_device) {
      naim::RuntimeGpuNode node;
      node.name = name;
      node.node_name = "local-hostd";
      node.gpu_device = gpu_device;
      return node;
    };

  state.worker_group.infer_instance_name = "infer-maglev";
  state.worker_group.members = {
    make_worker_member("worker-lt-cypher-ai", "infer-lt-cypher-ai", "0"),
    make_worker_member("worker-maglev-a", "infer-maglev", "1"),
    make_worker_member("worker-maglev-b", "infer-maglev", "2"),
  };
  state.runtime_gpu_nodes = {
    make_runtime_gpu_node("worker-lt-cypher-ai", "0"),
    make_runtime_gpu_node("worker-maglev-a", "1"),
    make_runtime_gpu_node("worker-maglev-b", "2"),
  };

  return state;
}

void TestPlaneScopedHostObservationsPayloadFiltersForeignEntities() {
  const std::string db_path = MakeTempDbPath("plane-scoped-observations");
  naim::ControllerStore store(db_path);
  store.Initialize();

  const naim::controller::ControllerRuntimeSupportService runtime_support_service;
  const std::string now = runtime_support_service.UtcNowSqlTimestamp();

  naim::HostObservation observation;
  observation.node_name = "local-hostd";
  observation.status = naim::HostObservationStatus::Applied;
  observation.heartbeat_at = now;
  observation.observed_state_json =
    naim::SerializeDesiredStateJson(BuildMixedObservedState());

  naim::RuntimeStatus lt_runtime_status;
  lt_runtime_status.plane_name = "lt-cypher-ai";
  lt_runtime_status.instance_name = "infer-lt-cypher-ai";
  lt_runtime_status.runtime_backend = "llama.cpp";
  lt_runtime_status.runtime_phase = "running";
  lt_runtime_status.launch_ready = true;
  observation.runtime_status_json = naim::SerializeRuntimeStatusJson(lt_runtime_status);

  observation.instance_runtime_json = naim::SerializeRuntimeStatusListJson({
    naim::RuntimeProcessStatus{
                               "infer-lt-cypher-ai", "infer", "local-hostd", "", "", "running", now, now, 101, 0,
                               true},
    naim::RuntimeProcessStatus{
                               "worker-lt-cypher-ai", "worker", "local-hostd", "", "0", "running", now, now, 102, 0,
                               true},
    naim::RuntimeProcessStatus{
                               "app-lt-cypher-ai", "app", "local-hostd", "", "", "running", now, now, 103, 0, true},
    naim::RuntimeProcessStatus{
                               "infer-maglev", "infer", "local-hostd", "", "", "running", now, now, 201, 0, true},
    naim::RuntimeProcessStatus{
                               "worker-maglev-a", "worker", "local-hostd", "", "1", "running", now, now, 202, 0,
                               true},
    naim::RuntimeProcessStatus{
                               "worker-maglev-b", "worker", "local-hostd", "", "2", "running", now, now, 203, 0,
                               true},
    naim::RuntimeProcessStatus{
                               "app-maglev", "app", "local-hostd", "", "", "running", now, now, 204, 0, true},
    naim::RuntimeProcessStatus{
                               "skills-maglev", "skills", "local-hostd", "", "", "running", now, now, 205, 0, true},
    naim::RuntimeProcessStatus{
                               "webgateway-maglev", "browsing", "local-hostd", "", "", "running", now, now, 206, 0,
                               true},
  });

  naim::GpuTelemetrySnapshot gpu_telemetry;
  gpu_telemetry.source = "nvidia-smi";
  gpu_telemetry.collected_at = now;
  gpu_telemetry.devices = {
                           naim::GpuDeviceTelemetry{
                                                    "0", 24576, 8192, 16384, 10, 0, false,
                                                    {naim::GpuProcessTelemetry{102, 8192, "worker-lt-cypher-ai"}}},
                           naim::GpuDeviceTelemetry{
                                                    "1", 24576, 8192, 16384, 20, 0, false,
                                                    {naim::GpuProcessTelemetry{202, 6144, "worker-maglev-a"},
                                                     naim::GpuProcessTelemetry{999, 2048, "unknown"}}},
                           };
  observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(gpu_telemetry);

  naim::DiskTelemetrySnapshot disk_telemetry;
  disk_telemetry.source = "hostd";
  disk_telemetry.collected_at = now;
  const auto make_disk_telemetry_record =
    [](const std::string& disk_name,
       const std::string& plane_name,
       const std::string& mount_point) {
      naim::DiskTelemetryRecord record;
      record.disk_name = disk_name;
      record.plane_name = plane_name;
      record.node_name = "local-hostd";
      record.mount_point = mount_point;
      record.runtime_state = "mounted";
      record.health = "ok";
      return record;
    };
  disk_telemetry.items = {
    make_disk_telemetry_record("lt-shared", "lt-cypher-ai", "/lt/shared"),
    make_disk_telemetry_record("maglev-shared", "maglev", "/maglev/shared"),
  };
  observation.disk_telemetry_json = naim::SerializeDiskTelemetryJson(disk_telemetry);

  store.UpsertHostObservation(observation);

  const naim::controller::ReadModelService service(runtime_support_service);
  const json payload =
    service.BuildHostObservationsPayload(db_path, std::nullopt, "maglev", 300);

  Expect(
    payload.at("observations").size() == 1,
    "expected one observation in plane-scoped payload");
  const json& item = payload.at("observations").at(0);

  Expect(
    item.at("runtime_status").at("available").get<bool>() == false,
    "foreign runtime_status_json must not leak into plane-scoped payload");

  const json observed_state = item.at("observed_state");
  Expect(observed_state.is_object(), "plane-scoped observed_state should be materialized");
  Expect(
    observed_state.at("plane_name").get<std::string>() == "maglev",
    "observed_state should be rewritten to the selected plane");
  Expect(
    observed_state.at("instances").size() == 6,
    "observed_state should contain only maglev instances");
  for (const auto& instance : observed_state.at("instances")) {
    Expect(
      instance.at("plane_name").get<std::string>() == "maglev",
      "foreign instances must be removed from observed_state");
  }

  const json instance_runtimes = item.at("instance_runtimes").at("items");
  Expect(instance_runtimes.size() == 6, "expected only maglev runtime processes");
  bool saw_app_runtime = false;
  bool saw_skills_runtime = false;
  bool saw_webgateway_runtime = false;
  for (const auto& runtime_item : instance_runtimes) {
    const std::string instance_name = runtime_item.at("instance_name").get<std::string>();
    Expect(
      instance_name.find("lt-cypher-ai") == std::string::npos,
      "foreign runtime process leaked into plane-scoped payload");
    saw_app_runtime = saw_app_runtime || instance_name == "app-maglev";
    saw_skills_runtime = saw_skills_runtime || instance_name == "skills-maglev";
    saw_webgateway_runtime =
      saw_webgateway_runtime || instance_name == "webgateway-maglev";
  }
  Expect(saw_app_runtime, "app runtime status should be retained in plane-scoped payload");
  Expect(
    saw_skills_runtime,
    "skills runtime status should be retained in plane-scoped payload");
  Expect(
    saw_webgateway_runtime,
    "webgateway runtime status should be retained in plane-scoped payload");

  const json gpu_devices = item.at("gpu_telemetry").at("devices");
  Expect(gpu_devices.size() == 2, "gpu device list should remain node-scoped");
  for (const auto& device : gpu_devices) {
    for (const auto& process : device.at("processes")) {
      const std::string instance_name = process.at("instance_name").get<std::string>();
      Expect(
        instance_name == "unknown" || instance_name.find("lt-cypher-ai") == std::string::npos,
        "foreign gpu process leaked into plane-scoped payload");
    }
  }

  const json disk_items = item.at("disk_telemetry").at("items");
  Expect(disk_items.size() == 1, "expected only plane disk telemetry");
  Expect(
    disk_items.at(0).at("plane_name").get<std::string>() == "maglev",
    "foreign disk telemetry leaked into plane-scoped payload");

  std::cout << "ok: plane-scoped-host-observations-filter-foreign-entities" << '\n';
}

}  // namespace

// The rows of one node: work for a plane, a request with the answer for
// another user, a vault and a request that ended.
void TestHostAssignmentsPayloadOfEachKindOfRow() {
  const auto db_path = MakeTempDbPath("host-assignments");
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto add = [&](const std::string& type, const json& desired, const json& progress) {
    naim::HostAssignment assignment;
    assignment.node_name = "local-hostd";
    assignment.plane_name = type + ":row";
    assignment.max_attempts = 1;
    assignment.assignment_type = type;
    assignment.desired_state_json = desired.dump();
    assignment.status = naim::HostAssignmentStatus::Pending;
    store.EnqueueHostAssignments({assignment}, "test");
    const auto claimed = store.ClaimNextHostAssignment("local-hostd");
    Expect(claimed.has_value() && claimed->assignment_type == type, "claim the row " + type);
    Expect(store.UpdateHostAssignmentProgress(claimed->id, progress.dump()),
           "save the progress of " + type);
    Expect(store.TransitionClaimedHostAssignment(claimed->id,
                                                 naim::HostAssignmentStatus::Applied, "done"),
           "end the row " + type);
    return claimed->id;
  };
  add("apply-node-state", json::parse(naim::SerializeDesiredStateJson(BuildMixedObservedState())),
      {{"phase", "done"}});
  add("runtime-http-proxy", {{"target_port", 18080}, {"body", "private question"}},
      {{"phase", "completed"},
       {"response", {{"body", "private answer"}}},
       {"stream", {{"chunks", {"private answer"}}}}});
  add("knowledge-vault-apply", {{"service_id", "kv_default"}}, {{"phase", "started"}});
  const int compacted = add("knowledge-vault-http-proxy", {{"path", "/v1/search"}},
                            {{"response", {{"body", "private answer"}}}});
  Expect(store.CompactCompletedProxyAssignmentPayload(compacted), "release the ended request");

  const naim::controller::ControllerRuntimeSupportService runtime_support;
  const auto payload =
      naim::controller::ReadModelService(runtime_support).BuildHostAssignmentsPayload(
          db_path, std::nullopt);
  const auto& rows = payload.at("assignments");
  Expect(rows.size() == 4, "the list has each kind of row");
  Expect(payload.dump().find("private") == std::string::npos,
         "the list shows no request or answer of a user");
  for (const auto& row : rows) {
    const bool plane_state = row.at("assignment_type") == "apply-node-state";
    Expect(plane_state ? row.at("instance_count") ==
                             static_cast<int>(BuildMixedObservedState().instances.size())
                       : row.at("instance_count").is_null(),
           "only work for a plane has instances");
    Expect(row.at("progress").contains("phase") || row.at("id") == compacted,
           "the list keeps the phase");
  }
}

int read_model_service_tests() {
  TestPlaneScopedHostObservationsPayloadFiltersForeignEntities();
  TestHostAssignmentsPayloadOfEachKindOfRow();
  return 0;

}
