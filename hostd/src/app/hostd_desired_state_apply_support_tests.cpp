#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/host/app/hostd_bootstrap_model_support.h"
#include "naim/host/app/hostd_bootstrap_model_support_factory.h"
#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_compose_runtime_support.h"
#include "naim/host/app/hostd_desired_state_apply_plan_support.h"
#include "naim/host/app/hostd_desired_state_apply_support.h"
#include "naim/host/app/hostd_desired_state_display_support.h"
#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/app/hostd_disk_runtime_support.h"
#include "naim/host/app/hostd_file_support.h"
#include "naim/host/app/hostd_local_runtime_state_support.h"
#include "naim/host/app/hostd_local_state_path_support.h"
#include "naim/host/app/hostd_local_state_repository.h"
#include "naim/host/app/hostd_post_deploy_support.h"
#include "naim/host/app/hostd_reporting_support.h"
#include "naim/host/backend/hostd_backend.h"
#include "naim/host/config/node_agent_settings.h"
#include "naim/planning/execution_plan.h"
#include "naim/planning/planner.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/demo_state.h"
#include "naim/state/state_json.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class AppModelRelayBackend final : public naim::hostd::HostdBackend {
 public:
  nlohmann::json RequestFileTransferTicket(
      const std::string&,
      const std::string&,
      const std::vector<std::string>&, int read_id) override {
    Expect(read_id == 46, "expected the active app model assignment");
    return nlohmann::json{{"status", "not_available"}};
  }

  nlohmann::json RequestModelArtifactManifest(
      const std::string&,
      const std::string&,
      const std::vector<std::string>& source_paths, int read_id) override {
    Expect(read_id == 46, "expected the active app model assignment");
    ++manifest_request_count;
    requested_source_paths = source_paths;
    return nlohmann::json{{"status", "queued"}, {"assignment_id", 101}};
  }

  nlohmann::json LoadModelArtifactManifest(const std::string&, int assignment_id) override {
    Expect(assignment_id == 101, "relay manifest assignment id should match request");
    return nlohmann::json{
        {"status", "applied"},
        {"progress",
         {{"phase", "manifest-ready"},
          {"files",
           {{{"source_path", "/remote/qwen3-tts/config.json"},
             {"relative_path", "config.json"},
             {"size_bytes", config_bytes.size()},
             {"sha256", naim::ComputeSha256Hex(config_bytes)}},
            {{"source_path", "/remote/qwen3-tts/audio_tokenizer/config.json"},
             {"relative_path", "audio_tokenizer/config.json"},
             {"size_bytes", tokenizer_bytes.size()},
             {"sha256", naim::ComputeSha256Hex(tokenizer_bytes)}}}}}}};
  }

  nlohmann::json RequestModelArtifactChunk(
      const std::string&,
      const std::string&,
      const std::string& source_path,
      std::uintmax_t offset,
      std::uintmax_t max_bytes, int read_id) override {
    Expect(read_id == 46, "expected the active app model assignment");
    last_chunk_source_path = source_path;
    last_chunk_offset = offset;
    last_chunk_max_bytes = max_bytes;
    return nlohmann::json{{"status", "queued"}, {"assignment_id", ++chunk_assignment_id}};
  }

  nlohmann::json LoadModelArtifactChunk(const std::string&, int) override {
    const std::string bytes = BytesForPath(last_chunk_source_path);
    const std::uintmax_t end =
        std::min<std::uintmax_t>(bytes.size(), last_chunk_offset + last_chunk_max_bytes);
    const std::string chunk = bytes.substr(
        static_cast<std::size_t>(last_chunk_offset),
        static_cast<std::size_t>(end - last_chunk_offset));
    return nlohmann::json{
        {"status", "applied"},
        {"progress",
         {{"phase", "chunk-ready"},
          {"offset", last_chunk_offset},
          {"next_offset", end},
          {"eof", end >= bytes.size()},
          {"bytes_base64", naim::EncodeBytesBase64(
                               std::vector<unsigned char>(chunk.begin(), chunk.end()))}}}};
  }

  std::optional<naim::HostAssignment>
  ClaimNextHostAssignment(const std::string &, bool, bool, bool) override {
    return std::nullopt;
  }
  bool TransitionClaimedHostAssignment(
      int,
      naim::HostAssignmentStatus,
      const std::string&) override {
    return true;
  }
  bool UpdateHostAssignmentProgress(int, const nlohmann::json&) override {
    return true;
  }
  nlohmann::json ValidateFileTransferTicket(const std::string&, const std::string&) override {
    return nlohmann::json{{"status", "denied"}};
  }
  nlohmann::json RequestFileUploadTicket(
      const std::string&,
      const std::string&,
      const std::string&,
      const std::string&,
      std::uintmax_t,
      bool, int) override {
    return nlohmann::json{{"status", "not_available"}};
  }
  nlohmann::json ValidateFileUploadTicket(const std::string&, const std::string&) override {
    return nlohmann::json{{"status", "denied"}};
  }
  void UpsertHostObservation(const naim::HostObservation&) override {}
  void UpsertHostTelemetry(const naim::HostTelemetryFrame&) override {}
  void AppendEvent(const naim::EventRecord&) override {}
  void UpsertDiskRuntimeState(const naim::DiskRuntimeState&) override {}
  std::optional<naim::DiskRuntimeState> LoadDiskRuntimeState(
      const std::string&,
      const std::string&) override {
    return std::nullopt;
  }

  std::vector<std::string> requested_source_paths;
  int manifest_request_count = 0;
  std::string config_bytes = "{\"model\":\"voice\"}";
  std::string tokenizer_bytes = "{\"audio\":true}";

 private:
  std::string BytesForPath(const std::string& source_path) const {
    if (source_path == "/remote/qwen3-tts/config.json") {
      return config_bytes;
    }
    if (source_path == "/remote/qwen3-tts/audio_tokenizer/config.json") {
      return tokenizer_bytes;
    }
    throw std::runtime_error("unexpected chunk source path: " + source_path);
  }

  int chunk_assignment_id = 200;
  std::string last_chunk_source_path;
  std::uintmax_t last_chunk_offset = 0;
  std::uintmax_t last_chunk_max_bytes = 0;
};

}  // namespace

int hostd_desired_state_apply_support_tests() {
  namespace fs = std::filesystem;

  const naim::hostd::HostdCommandSupport command_support;
  const naim::hostd::HostdDesiredStatePathSupport path_support;
  const naim::hostd::HostdRuntimeTelemetrySupport runtime_telemetry_support;
  const naim::hostd::HostdLocalStatePathSupport local_state_path_support;
  const naim::hostd::HostdLocalStateRepository local_state_repository(local_state_path_support);
  const naim::hostd::HostdLocalRuntimeStateSupport local_runtime_state_support(
    path_support,
    local_state_repository,
    runtime_telemetry_support);
  const naim::hostd::HostdFileSupport file_support;
  const naim::hostd::HostdReportingSupport reporting_support;
  const naim::hostd::HostdPeerImageSupport peer_images(command_support);
  const naim::hostd::HostdComposeRuntimeSupport compose_support(command_support, peer_images);
  const naim::hostd::HostdDesiredStateDisplaySupport display_support(path_support);
  const naim::hostd::HostdDiskRuntimeSupport disk_support(
    command_support,
    path_support,
    file_support);
  const naim::hostd::HostdDesiredStateApplyPlanSupport apply_plan_support(
    command_support,
    compose_support,
    disk_support,
    file_support);
  const naim::hostd::HostdPostDeploySupport post_deploy_support(command_support);
  const naim::hostd::NodeAgentSettings settings;
  const naim::hostd::HostdBootstrapModelSupportFactory bootstrap_support_factory(
    path_support,
    command_support,
    file_support,
    reporting_support,
    settings.hugging_face);
  const auto bootstrap_support = bootstrap_support_factory.Create();
  const naim::hostd::HostdDesiredStateApplySupport support(
    path_support,
    apply_plan_support,
    disk_support,
    post_deploy_support,
    local_state_repository,
    local_runtime_state_support,
    bootstrap_support,
    settings.compose);

  const fs::path temp_root =
    fs::temp_directory_path() /
    ("naim-hostd-desired-state-apply-support-tests-" +
     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code cleanup_error;
  fs::remove_all(temp_root, cleanup_error);
  fs::create_directories(temp_root);

  const std::string storage_root = "/mnt/test-storage";
  const std::optional<std::string> runtime_root = (temp_root / "runtime").string();
  const std::string state_root = (temp_root / "state").string();
  const std::string artifacts_root = (temp_root / "artifacts").string();

  const naim::DesiredState full_state =
    path_support.RebaseStateForRuntimeRoot(
      naim::BuildDemoState(),
      storage_root,
      runtime_root);
  const naim::DesiredState node_state = naim::SliceDesiredStateForNode(full_state, "node-a");
  const std::string node_name = "node-a";
  const std::string plane_name = node_state.plane_name;
  const auto compose_plan = naim::FindNodeComposePlan(node_state, node_name, {});
  Expect(compose_plan.has_value(), "demo node should have a compose plan");
  const auto execution_plans =
    naim::BuildNodeExecutionPlans(std::nullopt, node_state, artifacts_root);
  std::optional<naim::NodeExecutionPlan> execution_plan;
  for (const auto& plan : execution_plans) {
    if (plan.node_name == node_name) {
      execution_plan = plan;
      break;
    }
  }
  Expect(execution_plan.has_value(), "demo node should have an execution plan");

  apply_plan_support.ApplyNodePlan(
    *execution_plan,
    node_state,
    *compose_plan,
    storage_root,
    runtime_root,
    naim::hostd::ComposeMode::Skip,
    nullptr,
    {});

  local_state_repository.SaveLocalAppliedState(state_root, node_name, node_state, plane_name, 5);
  local_state_repository.RewriteAggregateLocalState(state_root, node_name);

  std::optional<std::string> infer_runtime_config_path;
  for (const auto& operation : execution_plan->operations) {
    if (operation.kind == naim::HostOperationKind::WriteInferRuntimeConfig) {
      infer_runtime_config_path = operation.target;
      break;
    }
  }
  Expect(
    infer_runtime_config_path.has_value(),
    "initial apply should expose an infer runtime config path");
  fs::remove(*infer_runtime_config_path);
  fs::remove(execution_plan->compose_file_path);
  Expect(
    !fs::exists(*infer_runtime_config_path) &&
      !fs::exists(execution_plan->compose_file_path),
    "runtime artifacts should be absent before the recovery apply");

  std::vector<std::string> phases;
  support.ApplyDesiredNodeState(
    node_state,
    artifacts_root,
    storage_root,
    runtime_root,
    state_root,
    naim::hostd::ComposeMode::Skip,
    "test-apply-support",
    7,
    42,
    nullptr,
    [&](const std::string& phase,
        const std::string&,
        const std::string&,
        int,
        const std::string&,
        const std::string&) {
      phases.push_back(phase);
    });

  const auto persisted_state =
    local_state_repository.LoadLocalAppliedState(state_root, node_name, plane_name);
  Expect(
    persisted_state.has_value(),
    "ApplyDesiredNodeState should keep local state after apply cycle");
  const auto generation =
    local_state_repository.LoadLocalAppliedGeneration(state_root, node_name, plane_name);
  Expect(generation.has_value() && *generation == 7, "ApplyDesiredNodeState should update generation");
  Expect(
    !phases.empty() && phases.back() == "completed",
    "ApplyDesiredNodeState should publish completed progress");
  Expect(
    std::find(phases.begin(), phases.end(), "starting-runtime") != phases.end(),
    "a new desired generation should reconcile compose even when state content is unchanged");
  Expect(
    fs::is_regular_file(*infer_runtime_config_path),
    "no-change apply should restore a missing infer runtime config");
  Expect(
    fs::is_regular_file(execution_plan->compose_file_path),
    "no-change apply should restore a missing compose artifact");

  support.AdoptDesiredNodeState(node_state, artifacts_root, runtime_root, state_root, std::nullopt);
  Expect(local_state_repository.LoadLocalAppliedGeneration(state_root, node_name, plane_name) == 7,
         "adoption without a generation should preserve a readable generation");
  std::ofstream(local_state_path_support.LocalPlaneStatePath(state_root, node_name, plane_name))
    << "broken";
  support.AdoptDesiredNodeState(node_state, artifacts_root, runtime_root, state_root, std::nullopt);
  const auto recovered = local_state_repository.LoadPlaneSnapshot(state_root, node_name, plane_name);
  Expect(recovered.state && !recovered.generation,
         "verified adoption should recover an unreadable snapshot without guessing a generation");

  naim::DesiredState stopped_node_state = node_state;
  stopped_node_state.instances.clear();
  local_state_repository.RemoveLocalAppliedPlaneState(
    state_root,
    node_name,
    plane_name);
  local_state_repository.RewriteAggregateLocalState(state_root, node_name);
  fs::create_directories(fs::path(artifacts_root) / plane_name / node_name);
  const fs::path stale_compose_path =
    fs::path(artifacts_root) / plane_name / node_name / "docker-compose.yml";
  {
    std::ofstream stale_compose(stale_compose_path, std::ios::binary | std::ios::trunc);
    stale_compose << "name: stale\nservices: {}\n";
  }
  std::vector<std::string> stop_phases;
  support.ApplyDesiredNodeState(
    stopped_node_state,
    artifacts_root,
    storage_root,
    runtime_root,
    state_root,
    naim::hostd::ComposeMode::Skip,
    "test-stop-support",
    8,
    43,
    nullptr,
    [&](const std::string& phase,
        const std::string&,
        const std::string&,
        int,
        const std::string&,
        const std::string&) {
      stop_phases.push_back(phase);
    });
  Expect(
    !fs::exists(stale_compose_path),
    "stopped desired state should remove stale compose artifact even when local state is empty");
  const auto stopped_persisted_state =
    local_state_repository.LoadLocalAppliedState(state_root, node_name, plane_name);
  Expect(
    stopped_persisted_state.has_value(),
    "stopped state should persist disk ownership without runtime instances");
  Expect(
    stopped_persisted_state->instances.empty(),
    "stopped state should persist without runtime instances");
  const auto stopped_generation =
    local_state_repository.LoadLocalAppliedGeneration(state_root, node_name, plane_name);
  Expect(
    stopped_generation.has_value() && *stopped_generation == 8,
    "stopped state should persist the applied generation");
  Expect(
    std::find(stop_phases.begin(), stop_phases.end(), "stopping-runtime") !=
      stop_phases.end(),
    "stopped empty state should publish stale runtime cleanup progress");

  unsetenv("NAIM_NODE_MODEL_LIBRARY_ROOTS");
  const auto model_storage = temp_root / "storage";
  const auto library = model_storage / "models";
  fs::create_directories(library);
  const fs::path app_model_source = library / "voice-source.bin";
  const fs::path app_model_target =
      temp_root / "runtime" / "app-models" / "voice-module" / "model.bin";
  {
    std::ofstream source(app_model_source, std::ios::binary | std::ios::trunc);
    source << "voice-model";
  }
  fs::create_directories(app_model_target);

  naim::DesiredState voice_model_state;
  voice_model_state.plane_name = "voice-model-plane";
  voice_model_state.plane_shared_disk_name = "voice-model-shared";
  voice_model_state.control_root = "/naim/shared/control/voice-model-plane";
  voice_model_state.nodes.push_back({.name = node_name, .platform = "linux"});
  voice_model_state.disks.push_back(
      naim::DiskSpec{
          .name = voice_model_state.plane_shared_disk_name,
          .kind = naim::DiskKind::PlaneShared,
          .plane_name = voice_model_state.plane_name,
          .node_name = node_name,
          .host_path = (temp_root / "runtime" / "voice-model-shared").string(),
          .container_path = "/naim/shared",
          .size_gb = 1,
      });
  naim::InstanceSpec voice_instance;
  voice_instance.name = "voice-module";
  voice_instance.role = naim::InstanceRole::VoiceModule;
  voice_instance.plane_name = voice_model_state.plane_name;
  voice_instance.node_name = node_name;
  voice_instance.image = "naim/voice-module:dev";
  voice_instance.command = "/runtime/bin/naim-voice-moduled";
  voice_instance.shared_disk_name = voice_model_state.plane_shared_disk_name;
  voice_instance.app_model_mounts.push_back(
      naim::AppModelMountSpec{
          .name = "whisper",
          .source_path = app_model_source.string(),
          .source_paths = {app_model_source.string()},
          .host_path = app_model_target.string(),
          .mount_path = "/models/whisper/model.bin",
          .env_var = "WHISPER_MODEL_PATH",
      });
  voice_model_state.instances.push_back(std::move(voice_instance));

  const auto expect_denied = [&](naim::DesiredState state, const std::string& reason) {
    try {
      support.ApplyDesiredNodeState(state, artifacts_root, model_storage.string(), runtime_root,
                                    state_root, naim::hostd::ComposeMode::Skip, "model-test",
                                    9, 44, nullptr, {});
    } catch (const std::runtime_error& error) {
      if (std::string(error.what()).contains(reason)) return;
      throw;
    }
    throw std::runtime_error("expected rejection of an invalid local model source");
  };
  const auto outside = temp_root / "outside.bin";
  std::ofstream(outside) << "fixture";
  fs::create_symlink(outside, library / "link.bin");
  for (const auto& path : {outside, library / "link.bin", library}) {
    auto invalid = voice_model_state;
    invalid.instances.front().app_model_mounts.front().source_path = path.string();
    expect_denied(invalid, "configured model library");
    invalid = voice_model_state;
    invalid.instances.front().app_model_mounts.front().source_paths = {path.string()};
    expect_denied(invalid, "configured model library");
  }
  Expect(fs::is_directory(app_model_target), "invalid sources must not change the target");

  setenv("NAIM_NODE_PLANE_MOUNT_ROOTS", "", 1);
  const auto excluded_mount = temp_root / "excluded-mount";
  {
    auto invalid = voice_model_state;
    invalid.disks.front().host_path = excluded_mount.string();
    expect_denied(invalid, "NAIM_NODE_PLANE_MOUNT_ROOTS");
    Expect(!fs::exists(excluded_mount), "a rejected plane created an external disk directory");
  }
  {
    auto invalid = voice_model_state;
    invalid.instances.front().app_model_mounts.front().host_path = excluded_mount.string();
    expect_denied(invalid, "NAIM_NODE_PLANE_MOUNT_ROOTS");
    const auto target_link = fs::path(runtime_root.value()) / "mount-target-link";
    fs::create_symlink(outside, target_link);
    invalid.instances.front().app_model_mounts.front().host_path = target_link.string();
    expect_denied(invalid, "NAIM_NODE_PLANE_MOUNT_ROOTS");
  }

  support.ApplyDesiredNodeState(
    voice_model_state,
    artifacts_root,
    model_storage.string(),
    runtime_root,
    state_root,
    naim::hostd::ComposeMode::Skip,
    "test-voice-app-model",
    9,
    44,
    nullptr,
    {});
  Expect(
    fs::is_regular_file(app_model_target),
    "app model materialization should replace stale directories for voice-module instances");
  {
    std::ifstream target(app_model_target, std::ios::binary);
    std::string contents;
    std::getline(target, contents);
    Expect(
      contents == "voice-model",
      "app model materialization should copy source bytes for non-app instances");
  }

  unsetenv("NAIM_NODE_PLANE_MOUNT_ROOTS");

  const auto additional_root = temp_root / "additional-models";
  const auto configured_roots = library.string() + ":" + additional_root.string();
  setenv("NAIM_NODE_MODEL_LIBRARY_ROOTS", configured_roots.c_str(), 1);
  const fs::path directory_model_source = additional_root / "voice-maker-source";
  const fs::path directory_model_target =
      temp_root / "runtime" / "app-models" / "voice-maker" / "qwen3-tts";
  fs::create_directories(directory_model_source / "audio_tokenizer");
  {
    std::ofstream config(directory_model_source / "config.json", std::ios::binary | std::ios::trunc);
    config << "{\"model\":\"voice\"}";
    std::ofstream tokenizer(
        directory_model_source / "audio_tokenizer" / "config.json",
        std::ios::binary | std::ios::trunc);
    tokenizer << "{\"audio\":true}";
  }
  {
    fs::create_directories(directory_model_target.parent_path());
    std::ofstream stale_file(directory_model_target, std::ios::binary | std::ios::trunc);
    stale_file << "stale";
  }

  naim::DesiredState voice_maker_model_state = voice_model_state;
  voice_maker_model_state.plane_name = "voice-maker-model-plane";
  voice_maker_model_state.plane_shared_disk_name = "voice-maker-model-shared";
  voice_maker_model_state.disks.front().name = voice_maker_model_state.plane_shared_disk_name;
  voice_maker_model_state.disks.front().plane_name = voice_maker_model_state.plane_name;
  voice_maker_model_state.instances.clear();
  naim::InstanceSpec voice_maker_instance;
  voice_maker_instance.name = "voice-maker";
  voice_maker_instance.role = naim::InstanceRole::VoiceMaker;
  voice_maker_instance.plane_name = voice_maker_model_state.plane_name;
  voice_maker_instance.node_name = node_name;
  voice_maker_instance.image = "naim/voice-maker:dev";
  voice_maker_instance.command = "python3 /runtime/voice-maker/server.py";
  voice_maker_instance.shared_disk_name = voice_maker_model_state.plane_shared_disk_name;
  voice_maker_instance.app_model_mounts.push_back(
      naim::AppModelMountSpec{
          .name = "qwen3-tts",
          .source_path = directory_model_source.string(),
          .source_paths = {
              (directory_model_source / "config.json").string(),
              (directory_model_source / "audio_tokenizer" / "config.json").string(),
          },
          .host_path = directory_model_target.string(),
          .mount_path = "/models/qwen3-tts",
          .env_var = "QWEN3_TTS_MODEL_PATH",
      });
  voice_maker_model_state.instances.push_back(std::move(voice_maker_instance));

  fs::create_symlink(outside, directory_model_source / "nested-link");
  expect_denied(voice_maker_model_state, "link or special file");
  fs::remove(directory_model_source / "nested-link");

  support.ApplyDesiredNodeState(
    voice_maker_model_state,
    artifacts_root,
    model_storage.string(),
    runtime_root,
    state_root,
    naim::hostd::ComposeMode::Skip,
    "test-voice-maker-app-model",
    10,
    45,
    nullptr,
    {});
  Expect(
    fs::is_regular_file(directory_model_target / "config.json"),
    "app model materialization should copy directory model files for voice-maker instances");
  Expect(
    fs::is_regular_file(directory_model_target / "audio_tokenizer" / "config.json"),
    "app model materialization should preserve directory model subdirectories");

  unsetenv("NAIM_NODE_MODEL_LIBRARY_ROOTS");
  const fs::path remote_directory_model_target =
      temp_root / "runtime" / "app-models" / "voice-maker-remote" / "qwen3-tts";
  naim::DesiredState remote_voice_maker_state = voice_maker_model_state;
  remote_voice_maker_state.plane_name = "remote-voice-maker-model-plane";
  remote_voice_maker_state.plane_shared_disk_name = "remote-voice-maker-model-shared";
  remote_voice_maker_state.disks.front().name =
      remote_voice_maker_state.plane_shared_disk_name;
  remote_voice_maker_state.disks.front().plane_name = remote_voice_maker_state.plane_name;
  remote_voice_maker_state.instances.clear();
  naim::InstanceSpec remote_voice_maker_instance;
  remote_voice_maker_instance.name = "voice-maker";
  remote_voice_maker_instance.role = naim::InstanceRole::VoiceMaker;
  remote_voice_maker_instance.plane_name = remote_voice_maker_state.plane_name;
  remote_voice_maker_instance.node_name = node_name;
  remote_voice_maker_instance.image = "naim/voice-maker:dev";
  remote_voice_maker_instance.command = "python3 /runtime/voice-maker/server.py";
  remote_voice_maker_instance.shared_disk_name =
      remote_voice_maker_state.plane_shared_disk_name;
  remote_voice_maker_instance.app_model_mounts.push_back(
      naim::AppModelMountSpec{
          .name = "qwen3-tts",
          .source_path = "/remote/qwen3-tts",
          .source_node_name = "storage-a",
          .source_paths = {
              "/remote/qwen3-tts/config.json",
              "/remote/qwen3-tts/audio_tokenizer/config.json",
          },
          .host_path = remote_directory_model_target.string(),
          .mount_path = "/models/qwen3-tts",
          .env_var = "QWEN3_TTS_MODEL_PATH",
      });
  remote_voice_maker_state.instances.push_back(std::move(remote_voice_maker_instance));

  AppModelRelayBackend relay_backend;
  support.ApplyDesiredNodeState(
    remote_voice_maker_state,
    artifacts_root,
    storage_root,
    runtime_root,
    state_root,
    naim::hostd::ComposeMode::Skip,
    "test-remote-voice-maker-app-model",
    11,
    46,
    &relay_backend,
    {});
  Expect(
    relay_backend.requested_source_paths.size() == 2,
    "remote app model relay should retain all requested source paths");
  Expect(
    fs::is_regular_file(remote_directory_model_target / "config.json"),
    "remote app model materialization should copy root files");
  Expect(
    fs::is_regular_file(remote_directory_model_target / "audio_tokenizer" / "config.json"),
    "remote app model materialization should preserve nested files");
  {
    std::ifstream target(remote_directory_model_target / "config.json", std::ios::binary);
    std::string contents;
    std::getline(target, contents);
    Expect(
      contents == relay_backend.config_bytes,
      "remote app model materialization should write relayed root bytes");
  }
  Expect(
    relay_backend.manifest_request_count == 1,
    "initial remote app model materialization should request one manifest");
  remote_voice_maker_state.instances.front().image = "naim/voice-maker:v2";
  support.ApplyDesiredNodeState(
    remote_voice_maker_state,
    artifacts_root,
    storage_root,
    runtime_root,
    state_root,
    naim::hostd::ComposeMode::Skip,
    "test-remote-voice-maker-app-model-cache",
    12,
    47,
    &relay_backend,
    {});
  Expect(
    relay_backend.manifest_request_count == 1,
    "verified remote app model cache should not contact an unavailable source node");

  fs::remove_all(temp_root, cleanup_error);

  std::cout << "ok: hostd-desired-state-apply-support-progress-and-generation\n";
  return 0;

}
