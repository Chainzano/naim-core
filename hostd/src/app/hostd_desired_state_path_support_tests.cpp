#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(__linux__)
#include <sys/stat.h>
#endif

#include <nlohmann/json.hpp>

#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/app/hostd_local_state_path_support.h"
#include "naim/host/app/hostd_local_state_repository.h"
#include "naim/host/app/hostd_model_status_admission.h"
#include "naim/host/app/hostd_runtime_telemetry_support.h"
#include "naim/planning/execution_plan.h"

namespace {

constexpr std::size_t kExpectedModelStatusMaxBytes = 1024 * 1024;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::DiskSpec BuildSharedDisk() {
  naim::DiskSpec disk;
  disk.name = "shared";
  disk.plane_name = "plane-a";
  disk.node_name = "node-a";
  disk.kind = naim::DiskKind::PlaneShared;
  disk.host_path = "/var/lib/naim/disks/plane-a/shared";
  disk.container_path = "/workspace/shared";
  return disk;
}

naim::DesiredState BuildState() {
  naim::DesiredState state;
  state.plane_name = "plane-a";
  state.control_root = "/workspace/shared/control/plane-a";
  state.disks.push_back(BuildSharedDisk());

  naim::InstanceSpec infer;
  infer.name = "infer-a";
  infer.role = naim::InstanceRole::Infer;
  infer.node_name = "node-a";
  state.instances.push_back(infer);
  return state;
}

}  // namespace

int hostd_desired_state_path_support_tests() {

  const naim::hostd::HostdDesiredStatePathSupport support;

  {
    namespace fs = std::filesystem;
    const auto root =
        fs::temp_directory_path() /
        ("naim-disk-path-alias-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / "runtime/shared");
    fs::create_directories(root / "other/shared");
    try {
      fs::create_directory_symlink(root / "runtime", root / "legacy-runtime");
      auto applied = BuildState();
      applied.nodes.push_back({.name = "node-a"});
      auto desired = applied;
      applied.disks.front().host_path =
          (root / "legacy-runtime/shared").string();
      desired.disks.front().host_path = (root / "runtime/shared").string();
      const auto has_disk_change = [&](const naim::DesiredState& before,
                                       const naim::DesiredState& after) {
        const auto plans =
            naim::BuildNodeExecutionPlans(before, after, root.string());
        return std::any_of(plans.begin(), plans.end(), [](const auto& plan) {
          return std::any_of(
              plan.operations.begin(), plan.operations.end(),
              [](const auto& op) {
                return op.kind == naim::HostOperationKind::RemoveDisk ||
                       op.kind == naim::HostOperationKind::EnsureDisk;
              });
        });
      };
      Expect(has_disk_change(applied, desired),
             "fixture must reproduce alias disk replacement");
      auto reconciled = support.ReconcileAppliedDiskPaths(applied, desired);
      Expect(!has_disk_change(reconciled, desired),
             "an existing alias of the same disk must not unmount or replace "
             "that disk");
      auto changed_owner = desired;
      changed_owner.disks.front().owner_name = "another-owner";
      Expect(has_disk_change(reconciled, changed_owner),
             "path reconciliation must preserve a real disk identity change");
      auto larger = desired;
      larger.disks.front().size_gb += 1;
      Expect(has_disk_change(reconciled, larger),
             "path reconciliation must preserve requested disk growth");
      for (const auto& path : {root / "other/shared", root / "missing"}) {
        auto distinct = desired;
        distinct.disks.front().host_path = path.string();
        reconciled = support.ReconcileAppliedDiskPaths(applied, distinct);
        Expect(
            reconciled.disks.front().host_path ==
                    applied.disks.front().host_path &&
                has_disk_change(reconciled, distinct),
            "distinct or absent paths must retain the disk replacement plan");
      }
      auto another_node = desired;
      another_node.disks.front().node_name = "node-b";
      Expect(support.ReconcileAppliedDiskPaths(applied, another_node)
                     .disks.front()
                     .host_path == applied.disks.front().host_path,
             "disk path aliases must not cross node identity");
    } catch (...) {
      fs::remove_all(root);
      throw;
    }
    fs::remove_all(root);
  }

  {
    auto state = BuildState();
    state.disks.front().host_path = "/var/lib/naim/disks/plane-a/shared";
    const auto rebased =
      support.RebaseStateForRuntimeRoot(state, "/mnt/storage", "/sandbox/runtime");
    Expect(
      rebased.disks.front().host_path ==
        "/sandbox/runtime/mnt/storage/disks/plane-a/shared",
      "RebaseStateForRuntimeRoot should rebase managed disk paths");
  }

  {
    bool rejected = false;
    try {
      auto state = BuildState();
      state.disks.front().host_path =
        "/var/lib/naim-node/runtime/var/lib/naim/storage/disks/plane-a/shared";
      (void)support.RebaseStateForRuntimeRoot(
        state,
        "/var/lib/naim-node/runtime",
        "/var/lib/naim-node/runtime");
    } catch (const std::exception&) {
      rejected = true;
    }
    Expect(
      rejected,
      "RebaseStateForRuntimeRoot should reject paths already under runtime_root");
  }

  {
    const auto control_path = support.ControlFilePathForNode(BuildState(), "node-a", "file.json");
    Expect(control_path.has_value(), "ControlFilePathForNode should resolve");
    Expect(
      *control_path == "/var/lib/naim/disks/plane-a/shared/control/plane-a/file.json",
      "ControlFilePathForNode should map into shared disk control root");
  }

  {
    const auto runtime_status = support.RuntimeStatusPathForNode(BuildState(), "node-a");
    Expect(runtime_status.has_value(), "RuntimeStatusPathForNode should resolve");
    Expect(
      *runtime_status ==
        "/var/lib/naim-node/model-runtime-control/plane-a/infer/infer-a/runtime-status.json",
      "RuntimeStatusPathForNode should prefer infer runtime status file");
  }

  {
    const auto shared_path = support.SharedDiskHostPathForContainerPath(
      BuildSharedDisk(),
      "/workspace/shared/models/gguf/model.gguf",
      "models/fallback.gguf");
    Expect(
      shared_path == "/var/lib/naim/disks/plane-a/shared/models/gguf/model.gguf",
      "SharedDiskHostPathForContainerPath should preserve relative path");
  }

  {
    const auto live_path = support.LiveManagedPathForRuntimePath(
      "/var/lib/naim/storage/runtime/var/lib/naim/storage/disks/planes/plane-a/shared/control/plane-a/desired-state.v2.json",
      "/var/lib/naim/storage",
      std::optional<std::string>("/var/lib/naim/storage/runtime"));
    Expect(live_path.has_value(), "LiveManagedPathForRuntimePath should resolve rebased runtime path");
    Expect(
      *live_path == "/var/lib/naim/disks/planes/plane-a/shared/control/plane-a/desired-state.v2.json",
      "LiveManagedPathForRuntimePath should map runtime storage path back to live managed disk");
  }

  {
    auto state = BuildState();
    state.bootstrap_model = naim::BootstrapModelSpec{};
    state.bootstrap_model->model_id = "admitted-model";
    state.bootstrap_model->served_model_name = "admitted-alias";
    state.bootstrap_model->local_path = "/operator/models/admitted.gguf";
    naim::RuntimeStatus planted;
    planted.controller_url = "https://unrelated.invalid/controller";
    planted.upstream_models_url = "https://unrelated.invalid/models";
    planted.gateway_listen = "https://unrelated.invalid/gateway";
    planted.active_model_id = "unrelated-model";
    planted.model_path = "/etc/naim/synthetic-key";
    planted.cached_local_model_path = planted.model_path;
    planted.aliases = {"unrelated-alias"};
    planted.runtime_pid = 123456;
    planted.engine_pid = 123457;
    planted.supervisor_pid = 123458;
    planted.ready = true;
    const auto admitted = naim::hostd::HostdModelStatusAdmission{}.Admit(planted, state, state.instances.front());
    Expect(admitted.controller_url.empty() &&
               admitted.upstream_models_url.starts_with("http://127.0.0.1:") &&
               admitted.gateway_listen.starts_with("http://127.0.0.1:") &&
               admitted.model_path == *state.bootstrap_model->local_path &&
               admitted.active_model_id == "admitted-model" &&
               admitted.active_served_model_name == "admitted-alias" &&
               admitted.runtime_pid == 0 && admitted.engine_pid == 0 && admitted.supervisor_pid == 0 &&
               admitted.ready,
           "model observations must retain readiness without selecting endpoints, keys, identities or PIDs");

    state.instances.front().environment["NAIM_REPLICA_UPSTREAMS"] =
        "http://127.0.0.1:8001,http://127.0.0.1:8002";
    planted.replica_health_managed = true;
    planted.replica_groups_expected = planted.replica_groups_ready = 1;
    planted.replica_health_unix_ms = 1234;
    const auto mismatch = naim::hostd::HostdModelStatusAdmission{}.Admit(
        planted, state, state.instances.front());
    Expect(!mismatch.ready && mismatch.replica_groups_expected == 2 &&
               mismatch.replica_groups_ready == 0 && mismatch.replica_health_unix_ms == 0,
           "a snapshot for one endpoint cannot establish readiness for two");
    planted.replica_groups_expected = 2;
    planted.ready = false;
    const auto partial = naim::hostd::HostdModelStatusAdmission{}.Admit(
        planted, state, state.instances.front());
    Expect(partial.replica_groups_ready == 1 && partial.replica_health_unix_ms == 1234,
           "a matching snapshot must retain the observed capacity and time");
  }

#if defined(__linux__)
  if (::geteuid() == 0) {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / ("naim-model-status-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / "infer" / "infer-a");
    try {
      const auto status = root / "infer" / "infer-a" / "runtime-status.json";
      naim::RuntimeStatus body;
      body.instance_name = "infer-a";
      body.ready = true;
      std::ofstream(status) << naim::RuntimeStatusJsonCodec{}.Serialize(body);
      Expect(naim::hostd::HostdModelStatusAdmission{}.Load(status).has_value(),
             "a normal bounded model status must remain readable");
      fs::create_symlink(status, root / "leaf-link");
      Expect(!naim::hostd::HostdModelStatusAdmission{}.Load(root / "leaf-link").has_value(),
             "a model status leaf must not follow a symlink");
      fs::create_directory_symlink(root / "infer", root / "parent-link");
      Expect(!naim::hostd::HostdModelStatusAdmission{}.Load(root / "parent-link/infer-a/runtime-status.json").has_value(),
             "every model-writable status directory must reject symlinks");
      fs::create_hard_link(status, root / "inode-alias");
      Expect(!naim::hostd::HostdModelStatusAdmission{}.Load(status).has_value(),
             "model status must reject a host inode alias");
      fs::remove(root / "inode-alias");
      const auto fifo = root / "fifo";
      Expect(::mkfifo(fifo.c_str(), 0600) == 0, "FIFO fixture must be created");
      Expect(!naim::hostd::HostdModelStatusAdmission{}.Load(fifo).has_value(),
             "a FIFO status must be unavailable without waiting for a writer");
      fs::resize_file(status, kExpectedModelStatusMaxBytes + 1);
      Expect(!naim::hostd::HostdModelStatusAdmission{}.Load(status).has_value(),
             "oversized status must not consume an unbounded root read");
    } catch (...) {
      fs::remove_all(root);
      throw;
    }
    fs::remove_all(root);
  }
#endif

#if defined(__linux__)
  {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / ("naim-process-scope-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root);
    const auto log = root / "calls.jsonl";
    const std::vector<std::string> names = {"PATH", "NAIM_QA_PROCESS_LOG", "NAIM_QA_PROCESS_CASE"};
    std::map<std::string, std::optional<std::string>> previous;
    for (const auto& name : names) {
      const auto* value = std::getenv(name.c_str());
      previous[name] = value == nullptr ? std::nullopt : std::optional<std::string>(value);
    }
    const auto restore = [&] {
      for (const auto& [name, value] : previous) {
        if (value.has_value()) ::setenv(name.c_str(), value->c_str(), 1);
        else ::unsetenv(name.c_str());
      }
      fs::remove_all(root);
    };
    try {
      // This process-local PATH contains only a synthetic Docker response
      // fixture. No real Docker daemon or GPU command is contacted.
      std::ofstream(root / "docker") << R"PY(#!/usr/bin/python3
import json,os,sys
args=sys.argv[1:]
with open(os.environ['NAIM_QA_PROCESS_LOG'],'a') as output:
 output.write(json.dumps(args)+'\n')
if args[0]=='version': sys.exit(0)
if args[0]=='ps':
 project='label=com.docker.compose.project=naim-plane-a-node-a' in args
 foreign='label=com.docker.compose.project=naim-plane-b-node-a' in args
 child='label=io.naim.voice-maker-component=model' in args
 case=os.environ.get('NAIM_QA_PROCESS_CASE','normal')
 if foreign or not project: print('f'*12)
 elif child:
  print('b'*12)
  if case=='ambiguous': print('d'*12)
 elif 'label=com.docker.compose.service=ordinary' in args: print('a'*12)
 else: print('c'*12)
elif args[0]=='top':
 print('PID COMM ARGS')
 pid={'a'*12:11111,'b'*12:22222,'c'*12:33333,'f'*12:99999}[args[1]]
 print(str(pid)+' python3 python3 synthetic-worker')
)PY";
      fs::permissions(root / "docker", fs::perms::owner_all);
      ::setenv("PATH", (root.string() + ":/usr/bin:/bin").c_str(), 1);
      ::setenv("NAIM_QA_PROCESS_LOG", log.c_str(), 1);
      ::setenv("NAIM_QA_PROCESS_CASE", "normal", 1);
      auto state = BuildState();
      state.instances.clear();
      for (const auto& [name, role] : std::vector<std::pair<std::string, naim::InstanceRole>>{
               {"ordinary", naim::InstanceRole::Worker}, {"voice", naim::InstanceRole::VoiceMaker}}) {
        naim::InstanceSpec instance;
        instance.name = name;
        instance.node_name = "node-a";
        instance.plane_name = "plane-a";
        instance.role = role;
        state.instances.push_back(instance);
      }
      const naim::hostd::HostdLocalStatePathSupport paths;
      const naim::hostd::HostdLocalStateRepository repository(paths);
      const auto state_root = (root / "applied").string();
      repository.SaveLocalAppliedState(state_root, "node-a", state, "plane-a");
      const naim::hostd::HostdRuntimeTelemetrySupport telemetry;
      auto observed_state = state;
      observed_state.instances.resize(1);
      observed_state.instances.front().role = naim::InstanceRole::Skills;
      auto private_disk = BuildSharedDisk();
      private_disk.kind = naim::DiskKind::SkillsPrivate;
      private_disk.owner_name = "ordinary";
      private_disk.host_path = (root / "skills").string();
      observed_state.disks.push_back(private_disk);
      fs::create_directories(private_disk.host_path);
      naim::RuntimeStatus forged;
      forged.instance_name = "voice";
      forged.instance_role = "voice-maker";
      forged.plane_name = "plane-b";
      forged.node_name = "foreign-node";
      std::ofstream(fs::path(private_disk.host_path) / "skills-runtime-status.json") <<
          naim::RuntimeStatusJsonCodec{}.Serialize(forged);
      repository.SaveLocalAppliedState(state_root, "node-a", observed_state, "plane-a");
      const auto observed = telemetry.LoadLocalInstanceRuntimeStatuses(state_root, "node-a", "plane-a");
      Expect(observed.size() == 1 && observed.front().instance_name == "ordinary" &&
                 observed.front().instance_role == "skills" && observed.front().plane_name == "plane-a" &&
                 observed.front().node_name == "node-a",
             "status text must not choose a model role, foreign name or project for PID resolution");
      repository.SaveLocalAppliedState(state_root, "node-a", state, "plane-a");
      const auto calls = [&] {
        std::vector<nlohmann::json> result;
        std::ifstream input(log);
        std::string line;
        while (std::getline(input, line)) result.push_back(nlohmann::json::parse(line));
        return result;
      };
      const auto ordinary = telemetry.CaptureServiceHostPids({"ordinary"}, state_root, "node-a", "plane-a");
      Expect(ordinary.pids.at("ordinary") == 11111 && ordinary.roles.at("ordinary") == naim::InstanceRole::Worker,
             "an ordinary victim must retain its trusted role and scoped PID");
      auto queries = calls();
      Expect(std::count_if(queries.begin(), queries.end(), [](const auto& value) { return value.at(0) == "ps"; }) == 1,
             "an ordinary capture must use only its existing container lookup");
      std::ofstream(log, std::ios::trunc).close();
      const auto voice = telemetry.CaptureServiceHostPids({"voice"}, state_root, "node-a", "plane-a");
      Expect(voice.pids.at("voice") == 22222 && voice.roles.at("voice") == naim::InstanceRole::VoiceMaker,
             "a voice victim must capture the managed model PID in its own project");
      state.instances.clear();
      repository.SaveLocalAppliedState(state_root, "node-a", state, "plane-a");
      Expect(voice.roles.at("voice") == naim::InstanceRole::VoiceMaker,
             "the captured role must survive removal from the applied plan");
      std::ofstream(log, std::ios::trunc).close();
      const auto unknown = telemetry.CaptureServiceHostPids({"voice"}, state_root, "node-a", "plane-a");
      Expect(!unknown.roles.at("voice").has_value() && unknown.pids.empty() && calls().empty(),
             "a recovery victim without prior authority must not guess a model PID");
      state.instances.push_back(naim::InstanceSpec{});
      state.instances.back().name = "voice";
      state.instances.back().node_name = "node-a";
      state.instances.back().role = naim::InstanceRole::VoiceMaker;
      repository.SaveLocalAppliedState(state_root, "node-a", state, "plane-a");
      ::setenv("NAIM_QA_PROCESS_CASE", "ambiguous", 1);
      bool rejected = false;
      try { (void)telemetry.CaptureServiceHostPids({"voice"}, state_root, "node-a", "plane-a"); }
      catch (const std::runtime_error&) { rejected = true; }
      Expect(rejected, "a duplicate managed model identity must not select the first PID");
      ::setenv("NAIM_QA_PROCESS_CASE", "normal", 1);
      std::vector<naim::RuntimeProcessStatus> statuses(2);
      for (auto& status : statuses) {
        status.instance_name = "ordinary";
        status.instance_role = "worker";
        status.node_name = "node-a";
      }
      statuses[0].plane_name = "plane-a";
      statuses[1].plane_name = "plane-b";
      telemetry.ResolveInstanceHostPids(&statuses);
      Expect(statuses[0].runtime_pid == 11111 && statuses[1].runtime_pid == 99999,
             "the same service name must not reuse a foreign project PID or cache entry");
      Expect(!telemetry.VerifyEvictionAssignment(state, "foreign-node", state_root, "victims=voice", voice),
             "an eviction snapshot must not cross its admitted node");
    } catch (...) { restore(); throw; }
    restore();
  }
#endif

  std::cout << "ok: hostd-desired-state-path-support-rebase-state\n";
  std::cout << "ok: hostd-desired-state-path-support-disk-alias-identity\n";
  std::cout << "ok: hostd-desired-state-path-support-reject-double-runtime-root\n";
  std::cout << "ok: hostd-desired-state-path-support-control-file\n";
  std::cout << "ok: hostd-desired-state-path-support-runtime-status\n";
  std::cout << "ok: hostd-desired-state-path-support-shared-disk-path\n";
  std::cout << "ok: hostd-desired-state-path-support-live-managed-path\n";
  return 0;

}
