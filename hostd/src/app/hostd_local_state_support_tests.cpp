#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(__linux__)
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>

#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/app/hostd_local_runtime_state_support.h"
#include "naim/host/app/hostd_local_state_path_support.h"
#include "naim/host/app/hostd_local_state_repository.h"
#include "naim/host/app/hostd_runtime_telemetry_support.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/state_json.h"

namespace {

using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::DesiredState BuildState(
  const std::string& plane_name,
  const std::string& node_name) {
  return naim::DesiredStateV2Renderer::Render(json{
                                                   {"version", 2},
                                                   {"plane_name", plane_name},
                                                   {"plane_mode", "llm"},
                                                   {"model",
                                                    {
                                                     {"source", {{"type", "local"}, {"path", "/models/qwen"}}},
                                                     {"materialization", {{"mode", "reference"}, {"local_path", "/models/qwen"}}},
                                                     {"served_model_name", "qwen-test"},
                                                     }},
                                                   {"runtime",
                                                    {{"engine", "llama.cpp"}, {"workers", 1}}},
                                                   {"placement", {{"execution_node", node_name}}},
                                                   {"infer", {{"replicas", 1}}},
                                                   {"worker", {{"gpu_device", "0"}}},
                                                   {"skills", {{"enabled", true}}},
                                                   {"app", {{"enabled", false}}},
                                                   });
}

naim::DesiredState BuildPartialLlmStateWithoutInfer(
  const std::string& plane_name,
  const std::string& node_name) {
  auto state = BuildState(plane_name, node_name);
  state.instances.erase(
    std::remove_if(
      state.instances.begin(),
      state.instances.end(),
      [](const naim::InstanceSpec& instance) {
        return instance.role == naim::InstanceRole::Infer;
      }),
    state.instances.end());
  state.disks.erase(
    std::remove_if(
      state.disks.begin(),
      state.disks.end(),
      [](const naim::DiskSpec& disk) { return disk.kind == naim::DiskKind::InferPrivate; }),
    state.disks.end());
  state.worker_group.infer_instance_name.clear();
  for (auto& member : state.worker_group.members) {
    member.infer_instance_name.clear();
  }
  return state;
}

#if defined(__linux__)
template <typename Write>
void ExpectInterruptedWrite(Write write) {
  const pid_t child = ::fork();
  Expect(child >= 0, "could not start the local state write test process");
  if (child == 0) {
    const rlimit limit{256, 256};
    if (std::signal(SIGXFSZ, SIG_IGN) == SIG_ERR || ::setrlimit(RLIMIT_FSIZE, &limit) != 0) {
      ::_exit(2);
    }
    try {
      write();
    } catch (const std::runtime_error&) {
      ::_exit(0);
    }
    ::_exit(1);
  }
  int status = 0;
  Expect(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
         "a partial file write must report an error");
}
#endif

}  // namespace

int hostd_local_state_support_tests() {
  namespace fs = std::filesystem;
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path temp_root =
    fs::temp_directory_path() / ("naim-hostd-local-state-tests-" + std::to_string(suffix));
  std::error_code cleanup_error;
  fs::remove_all(temp_root, cleanup_error);
  fs::create_directories(temp_root);

  const std::string state_root = temp_root.string();
  const std::string node_name = "local-hostd";
  const std::string plane_a = "plane-a";
  const std::string plane_b = "plane-b";
  const naim::hostd::HostdDesiredStatePathSupport desired_state_path_support;
  const naim::hostd::HostdRuntimeTelemetrySupport runtime_telemetry_support;
  const naim::hostd::HostdLocalStatePathSupport local_state_path_support;
  const naim::hostd::HostdLocalStateRepository local_state_repository(local_state_path_support);
  const naim::hostd::HostdLocalRuntimeStateSupport local_runtime_state_support(
    desired_state_path_support,
    local_state_repository,
    runtime_telemetry_support);

  {
    const std::string root = (temp_root / "node-summary").string();
    const auto path = local_state_path_support.LocalStatePath(root, node_name);
    const auto generation = local_state_path_support.LocalGenerationPath(root, node_name);
    fs::create_directories(local_state_path_support.LocalPlaneRoot(root, node_name, plane_a));
    auto state = BuildState(plane_a, node_name);
    std::ofstream(generation) << "8";
    Expect(!local_state_repository.LoadNodeSnapshot(root, node_name).generation,
           "a generation without a node state must not survive removal");
    std::ofstream(path) << naim::SerializeDesiredStateJson(state);
    local_state_repository.RemoveLocalAppliedPlaneState(root, node_name, plane_a);
    const auto old = local_state_repository.LoadNodeSnapshot(root, node_name);
    Expect(old.state && old.generation == 8, "read the old pair even with an empty plane directory");
    local_state_repository.SaveLocalAppliedState(root, node_name, state, plane_a, 9);
    local_state_repository.RewriteAggregateLocalState(root, node_name);
    const auto saved = json::parse(std::ifstream(path));
    Expect(saved.at("hostd_applied_generation") == 9, "save the generation in the node snapshot");
    const auto backup = (temp_root / "summary-only").string();
    const auto backup_path = local_state_path_support.LocalStatePath(backup, node_name);
    fs::create_directories(fs::path(backup_path).parent_path());
    std::ofstream(local_state_path_support.LocalGenerationPath(backup, node_name)) << "99";
    std::ofstream(backup_path) << saved;
    const auto restored = local_state_repository.LoadNodeSnapshot(backup, node_name);
    Expect(restored.state && restored.generation == 9, "ignore a stale node generation file");
    auto unknown = saved;
    unknown["hostd_applied_generation"] = nullptr;
    std::ofstream(backup_path) << unknown;
    Expect(!local_state_repository.LoadNodeSnapshot(backup, node_name).generation,
           "an unknown node generation must not use a previous value");
#if defined(__linux__)
    state.control_root = "/control/changed";
    local_state_repository.SaveLocalAppliedState(root, node_name, state, plane_a, 10);
    ExpectInterruptedWrite([&] {
      local_state_repository.RewriteAggregateLocalState(root, node_name);
    });
    Expect(json::parse(std::ifstream(path)) == saved,
           "a failed node summary write must preserve the previous complete snapshot");
#endif
    local_state_repository.RemoveLocalAppliedPlaneState(root, node_name, plane_a);
    // A rebuild that read the plane before removal publishes its old copy late.
    std::ofstream(path) << saved;
    const naim::hostd::HostdLocalStateRepository reopened(local_state_path_support);
    const auto empty = reopened.LoadNodeSnapshot(root, node_name);
    Expect(!empty.state && !empty.generation &&
             reopened.LoadAllLocalAppliedStates(root, node_name).empty(),
           "a restart before rebuilding must not restore a removed plane");
    reopened.RewriteAggregateLocalState(root, node_name);
    Expect(!fs::exists(path), "the last plane must leave no active node snapshot");

    reopened.SaveLocalAppliedState(root, node_name, BuildState(plane_b, node_name), plane_b, 11);
    Expect(reopened.LoadNodeSnapshot(root, node_name).generation == 11,
           "the marker must allow new plane snapshots");

#if defined(__linux__)
    const auto broken_root = (temp_root / "broken-link").string();
    fs::create_directories(local_state_path_support.LocalPlaneRoot(broken_root, node_name, plane_a));
    std::ofstream(local_state_path_support.LocalStatePath(broken_root, node_name)) << saved;
    fs::create_symlink("missing.json",
                       local_state_path_support.LocalPlaneStatePath(broken_root, node_name, plane_a));
    reopened.RemoveLocalAppliedPlaneState(broken_root, node_name, plane_a);
    Expect(!reopened.LoadNodeSnapshot(broken_root, node_name).state,
           "removal of a broken state link must also invalidate the old summary");
#endif

    const auto blocked_root = (temp_root / "marker-failure").string();
    reopened.SaveLocalAppliedState(blocked_root, node_name, state, plane_a, 11);
    fs::create_directories(fs::path(blocked_root) / node_name / "plane-records-only");
    bool blocked = false;
    try {
      reopened.RemoveLocalAppliedPlaneState(blocked_root, node_name, plane_a);
    } catch (const std::runtime_error&) {
      blocked = true;
    }
    Expect(blocked && reopened.LoadPlaneSnapshot(blocked_root, node_name, plane_a).generation == 11,
           "a marker failure must preserve the plane");
  }

  // Existing installations have separate state and generation files.
  const auto legacy = [&](const std::string& plane, int generation) {
    fs::create_directories(local_state_path_support.LocalPlaneRoot(state_root, node_name, plane));
    std::ofstream(local_state_path_support.LocalPlaneStatePath(state_root, node_name, plane))
      << naim::SerializeDesiredStateJson(BuildState(plane, node_name));
    std::ofstream(local_state_path_support.LocalPlaneGenerationPath(state_root, node_name, plane))
      << generation << "\n";
  };
  legacy(plane_a, 11);
  legacy(plane_b, 12);
  local_state_repository.RewriteAggregateLocalState(state_root, node_name);

  {
    const auto aggregate = local_state_path_support.LocalGenerationPath(state_root, node_name);
    const auto summary = local_state_path_support.LocalStatePath(state_root, node_name);
    const auto first =
        local_state_path_support.LocalPlaneGenerationPath(state_root, node_name, plane_a);
    const auto second =
        local_state_path_support.LocalPlaneGenerationPath(state_root, node_name, plane_b);
    bool write_rejected = false;
    try {
      local_state_repository.SaveLocalAppliedState(
        state_root, node_name, BuildState(plane_b, node_name), plane_b, -1);
    } catch (const std::invalid_argument&) {
      write_rejected = true;
    }
    Expect(write_rejected &&
             local_state_repository.LoadLocalAppliedGeneration(state_root, node_name, plane_b) == 12,
           "an invalid write must preserve the previous generation");
    for (const auto* invalid : {"", "  ", "12junk", "12\n13", "99999999999999999999", "-1"}) {
      std::ofstream(second) << invalid;
      bool rejected = false;
      try {
        (void)local_state_repository.LoadLocalAppliedGeneration(state_root, node_name, plane_b);
      } catch (const std::runtime_error&) {
        rejected = true;
      }
      Expect(rejected, "a direct read must reject an invalid generation");
    }
    std::ofstream(aggregate) << "bad";
    Expect(local_state_repository.LoadLocalAppliedGeneration(state_root, node_name) == 11,
           "a corrupt summary must fall back to readable plane generations");
    local_state_repository.RewriteAggregateLocalState(state_root, node_name);
    Expect(json::parse(std::ifstream(summary)).at("hostd_applied_generation") == 11,
           "a rewrite must skip a corrupt plane generation");
    std::ofstream(first) << "broken";
    local_state_repository.RewriteAggregateLocalState(state_root, node_name);
    Expect(json::parse(std::ifstream(summary)).at("hostd_applied_generation").is_null() &&
             !local_state_repository.LoadLocalAppliedGeneration(state_root, node_name),
           "no valid generation must leave no stale summary");
    Expect(fs::exists(first) && fs::exists(second), "keep damaged plane files for inspection");
    std::ofstream(first) << "0";
    std::ofstream(second) << "12\r\n";
    Expect(local_state_repository.LoadLocalAppliedGeneration(state_root, node_name, plane_a) == 0 &&
             local_state_repository.LoadLocalAppliedGeneration(state_root, node_name) == 12,
           "zero and a trailing line break must remain valid");
    legacy(plane_a, 11);
    const auto old = local_state_repository.LoadPlaneSnapshot(state_root, node_name, plane_a);
    Expect(old.state && old.generation == 11, "read the previous two-file format");
    auto next = *old.state;
    next.control_root = "/control/updated";
    local_state_repository.SaveLocalAppliedState(state_root, node_name, next, plane_a, 21);
    std::ofstream(first) << "broken";
    std::ofstream(aggregate) << "13";
    const auto node = local_state_repository.LoadNodeSnapshot(state_root, node_name);
    Expect(node.state && node.generation == 21,
           "a current plane snapshot must take priority over a stale node summary");
    const auto snapshot = local_state_repository.LoadPlaneSnapshot(state_root, node_name, plane_a);
    Expect(snapshot.state && snapshot.state->control_root == next.control_root &&
             snapshot.generation == 21,
           "the new state and generation must take priority over the old file");
    const auto path = local_state_path_support.LocalPlaneStatePath(state_root, node_name, plane_a);
    auto damaged = json::parse(std::ifstream(path));
    damaged["hostd_applied_generation"] = 4294967296ULL;
    std::ofstream(path) << damaged;
    std::ofstream(first) << "99";
    bool rejected = false;
    try {
      (void)local_state_repository.LoadPlaneSnapshot(state_root, node_name, plane_a);
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    Expect(rejected, "an invalid snapshot must not use the old generation file");
    local_state_repository.RewriteAggregateLocalState(state_root, node_name);
    Expect(local_state_repository.LoadLocalAppliedGeneration(state_root, node_name) == 12,
           "a damaged snapshot must not block other planes");
    local_state_repository.SaveLocalAppliedState(state_root, node_name, next, plane_a, std::nullopt);
    Expect(!local_state_repository.LoadLocalAppliedGeneration(state_root, node_name, plane_a),
           "an explicit null generation must not use the old generation file");
    local_state_repository.SaveLocalAppliedState(state_root, node_name, next, plane_a, 21);
    local_state_repository.RewriteAggregateLocalState(state_root, node_name);
  }

#if defined(__linux__)
  {
    ExpectInterruptedWrite([&] {
      local_state_repository.SaveLocalAppliedState(
        state_root, node_name, BuildState(plane_a, node_name), plane_a, 22);
    });
    const naim::hostd::HostdLocalStateRepository reopened(local_state_path_support);
    const auto saved = reopened.LoadPlaneSnapshot(state_root, node_name, plane_a);
    Expect(saved.state && saved.state->control_root == "/control/updated" &&
             saved.generation == 21,
           "a partial file write must preserve both values of the previous snapshot");
    const fs::path plane_root =
      local_state_path_support.LocalPlaneRoot(state_root, node_name, plane_a);
    for (const auto& entry : fs::directory_iterator(plane_root)) {
      Expect(!entry.path().filename().string().starts_with("applied-state.json.tmp-"),
             "a failed write must remove its temporary file");
    }
    std::cout << "ok: local-state-write-failure-preserves-earlier-state\n";
  }
#endif

  {
    const auto plane_a_path =
      local_state_path_support.LocalPlaneStatePath(state_root, node_name, plane_a);
    const auto plane_b_path =
      local_state_path_support.LocalPlaneStatePath(state_root, node_name, plane_b);
    std::ofstream(plane_a_path, std::ios::trunc).close();
    const auto remaining = local_state_repository.LoadAllLocalAppliedStates(state_root, node_name);
    Expect(remaining.size() == 1 && remaining.front().plane_name == plane_b,
           "an empty plane state must not block other planes");

    bool rejected = false;
    try {
      (void)local_state_repository.LoadLocalAppliedState(state_root, node_name, plane_a);
    } catch (const json::parse_error&) {
      rejected = true;
    }
    Expect(rejected, "a direct read must report a corrupt plane state");

    std::ofstream(plane_b_path, std::ios::trunc).close();
    Expect(local_state_repository.LoadAllLocalAppliedStates(state_root, node_name).empty(),
           "all corrupt plane records must not expose stale aggregate state");
    local_state_repository.RewriteAggregateLocalState(state_root, node_name);
    Expect(fs::exists(local_state_path_support.LocalStatePath(state_root, node_name)),
           "an unreadable set of plane states must preserve the earlier aggregate file");

    local_state_repository.SaveLocalAppliedState(
      state_root, node_name, BuildState(plane_b, node_name), plane_b);
    local_state_repository.RewriteAggregateLocalState(state_root, node_name);
    std::ifstream aggregate_file(local_state_path_support.LocalStatePath(state_root, node_name));
    const auto rebuilt = json::parse(aggregate_file);
    Expect(rebuilt.at("plane_name") == plane_b,
           "aggregate rewrite must save intact plane state when another plane is corrupt");
    local_state_repository.SaveLocalAppliedState(
      state_root, node_name, BuildState(plane_a, node_name), plane_a);
  }

  const fs::path plane_a_root =
    local_state_path_support.LocalPlaneRoot(state_root, node_name, plane_a);
  fs::create_directories(plane_a_root / "nested");
  {
    std::ofstream log_file(plane_a_root / "post-deploy.log");
    log_file << "hello";
  }
  {
    std::ofstream nested_file(plane_a_root / "nested" / "extra.txt");
    nested_file << "still here";
  }

  local_state_repository.RemoveLocalAppliedPlaneState(
    state_root,
    node_name,
    plane_a);
  local_state_repository.RewriteAggregateLocalState(state_root, node_name);

  Expect(!fs::exists(plane_a_root), "plane-a root should be removed recursively");
  Expect(
    !local_state_repository.LoadLocalAppliedState(state_root, node_name, plane_a).has_value(),
    "plane-a state should be absent after removal");
  Expect(
    local_state_repository.LoadLocalAppliedState(state_root, node_name, plane_b)
      .has_value(),
    "plane-b state should remain present");

  const auto aggregate_state =
    local_state_repository.LoadLocalAppliedState(state_root, node_name);
  Expect(aggregate_state.has_value(), "aggregate state should still exist");
  Expect(
    aggregate_state->instances.size() == 5,
    "aggregate should only contain plane-b runtime instances");
  Expect(
    std::all_of(
      aggregate_state->instances.begin(),
      aggregate_state->instances.end(),
      [&](const naim::InstanceSpec& instance) { return instance.plane_name == plane_b; }),
    "aggregate should only contain plane-b instances");
  Expect(
    local_runtime_state_support.ExpectedRuntimeStatusCountForNode(
      *aggregate_state,
      node_name) == 5,
    "plane-b runtime instances should all contribute runtime statuses");

  const std::string telemetry_plane = "plane-telemetry";
  naim::DesiredState telemetry_state = BuildState(telemetry_plane, node_name);
  naim::InstanceSpec webgateway;
  webgateway.name = "webgateway-" + telemetry_plane;
  webgateway.role = naim::InstanceRole::Browsing;
  webgateway.plane_name = telemetry_plane;
  webgateway.node_name = node_name;
  webgateway.private_disk_name = webgateway.name + "-private";
  telemetry_state.instances = {webgateway};
  naim::DiskSpec webgateway_disk;
  webgateway_disk.name = webgateway.private_disk_name;
  webgateway_disk.kind = naim::DiskKind::BrowsingPrivate;
  webgateway_disk.plane_name = telemetry_plane;
  webgateway_disk.owner_name = webgateway.name;
  webgateway_disk.node_name = node_name;
  webgateway_disk.host_path = (temp_root / "webgateway-private").string();
  webgateway_disk.container_path = "/naim/private";
  telemetry_state.disks = {webgateway_disk};
  local_state_repository.SaveLocalAppliedState(
    state_root,
    node_name,
    telemetry_state,
    telemetry_plane);
  fs::create_directories(webgateway_disk.host_path);
  naim::RuntimeStatus webgateway_status;
  webgateway_status.instance_name = webgateway.name;
  webgateway_status.instance_role = "webgateway";
  webgateway_status.node_name = node_name;
  webgateway_status.plane_name = telemetry_plane;
  webgateway_status.runtime_phase = "running";
  webgateway_status.ready = true;
  webgateway_status.launch_ready = true;
  webgateway_status.inference_ready = true;
  webgateway_status.replica_health_managed = true;
  webgateway_status.replica_health_unix_ms = 1797880000123;
  webgateway_status.replica_groups_expected = 2;
  webgateway_status.replica_groups_ready = 1;
  webgateway_status.replica_groups_degraded = 1;
  naim::SaveRuntimeStatusJson(
    webgateway_status,
    (fs::path(webgateway_disk.host_path) / "webgateway-runtime-status.json").string());
  const auto telemetry_statuses =
    runtime_telemetry_support.LoadLocalInstanceRuntimeStatuses(
      state_root,
      node_name,
      telemetry_plane);
  Expect(
    telemetry_statuses.size() == 1,
    "webgateway telemetry fixture should observe only its private synthetic service");
  Expect(
    std::any_of(
      telemetry_statuses.begin(),
      telemetry_statuses.end(),
      [&](const naim::RuntimeProcessStatus& status) {
        return status.instance_name == webgateway.name &&
               status.instance_role == "webgateway" &&
               status.ready;
      }),
    "webgateway runtime status should be collected from its private disk");
  Expect(!telemetry_statuses.front().replica_health,
         "non-infer instances must not report managed inference replica health");

  const std::string partial_plane = "plane-partial";
  const naim::DesiredState partial_state =
    BuildPartialLlmStateWithoutInfer(partial_plane, node_name);
  local_state_repository.SaveLocalAppliedState(
    state_root,
    node_name,
    partial_state,
    partial_plane);
  const auto reloaded_partial_state =
    local_state_repository.LoadLocalAppliedState(
      state_root,
      node_name,
      partial_plane);
  Expect(reloaded_partial_state.has_value(),
         "partial llm state should round-trip through local state persistence");
  Expect(reloaded_partial_state->plane_name == partial_plane,
         "partial llm state should preserve plane name");
  Expect(
    std::none_of(
      reloaded_partial_state->instances.begin(),
      reloaded_partial_state->instances.end(),
      [](const naim::InstanceSpec& instance) {
        return instance.role == naim::InstanceRole::Infer;
      }),
    "partial llm state should remain infer-free after round-trip");

  naim::DesiredState bad_state = BuildState("plane-c", node_name);
  naim::NodeInventory other_node;
  other_node.name = "remote-worker-a";
  other_node.platform = "linux";
  other_node.execution_mode = naim::HostExecutionMode::WorkerOnly;
  bad_state.nodes.push_back(std::move(other_node));
  bool threw = false;
  try {
    (void)local_state_repository.RequireSingleNodeName(bad_state);
  } catch (const std::exception&) {
    threw = true;
  }
  Expect(threw, "RequireSingleNodeName should reject non-sliced multi-node desired state");

  fs::remove_all(temp_root, cleanup_error);
  std::cout << "ok: aggregate-state-isolates-corrupt-plane\n";
  std::cout << "ok: recursive-plane-state-removal\n";
  std::cout << "ok: partial-llm-state-roundtrip\n";
  std::cout << "ok: require-single-node-sliced-state\n";
  std::cout << "ok: webgateway-runtime-telemetry\n";
  return 0;

}
