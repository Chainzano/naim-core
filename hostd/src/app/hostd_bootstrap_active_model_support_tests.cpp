#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/host/app/hostd_bootstrap_active_model_support.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}


naim::DesiredState BuildState(const std::string& shared_root) {
  naim::DesiredState state;
  state.plane_name = "plane-a";
  state.control_root = "/workspace/shared/control/plane-a";

  naim::DiskSpec disk;
  disk.name = "plane-a-shared";
  disk.plane_name = "plane-a";
  disk.node_name = "node-a";
  disk.kind = naim::DiskKind::PlaneShared;
  disk.host_path = shared_root;
  disk.container_path = "/workspace/shared";
  state.disks.push_back(disk);

  naim::NodeInventory node;
  node.name = "node-a";
  state.nodes.push_back(node);

  naim::InstanceSpec infer;
  infer.name = "infer-a";
  infer.role = naim::InstanceRole::Infer;
  infer.node_name = "node-a";
  state.instances.push_back(infer);

  naim::BootstrapModelSpec bootstrap_model;
  bootstrap_model.model_id = "model-a";
  state.bootstrap_model = bootstrap_model;
  return state;
}

}  // namespace

int hostd_bootstrap_active_model_support_tests() {
  namespace fs = std::filesystem;

  const naim::hostd::HostdDesiredStatePathSupport path_support;
  const naim::hostd::HostdBootstrapModelArtifactSupport artifact_support(path_support);
  const naim::hostd::HostdBootstrapActiveModelSupport support(artifact_support);

  const fs::path temp_root =
    fs::temp_directory_path() /
    ("naim-hostd-bootstrap-active-model-support-tests-" +
     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code cleanup_error;
  fs::remove_all(temp_root, cleanup_error);
  fs::create_directories(temp_root / "shared");

  auto state = BuildState((temp_root / "shared").string());
  state.interaction = naim::InteractionSettings{};
  state.interaction->thinking_enabled = false;
  support.PrepareBootstrapActiveModel(
    state,
    "node-a",
    (temp_root / "shared" / "models" / "gguf" / "model.gguf").string());

  const fs::path active_model_path =
    temp_root / "shared" / "control" / "plane-a" / "active-model.json";
  Expect(!fs::exists(active_model_path), "PrepareBootstrapActiveModel must not write shared metadata");
  const auto contents = support.PreparedModelSeed(state, "node-a").value();
  Expect(
    contents.find("\"runtime_model_path\": \"/workspace/shared/models/gguf/model.gguf\"") !=
      std::string::npos,
    "PrepareBootstrapActiveModel should store runtime model path");
  Expect(
    contents.find("\"--reasoning\"") != std::string::npos &&
      contents.find("\"off\"") != std::string::npos,
    "PrepareBootstrapActiveModel should disable runtime thinking when interaction thinking is off");


  Expect(support.PreparedModelSeed(state, "node-a") == std::optional<std::string>(contents),
         "the private seed must use the exact bootstrap body and selected path/llama arguments");
  auto changed_model = state;
  changed_model.bootstrap_model->model_id = "foreign-selected-model";
  Expect(!support.PreparedModelSeed(changed_model, "node-a").has_value() &&
             !support.PreparedModelSeed(state, "foreign-node").has_value(),
         "a private seed must not cross the admitted model state or node");
  // An attacker can change the legacy shared copy without changing this receipt.
  fs::create_directories(active_model_path.parent_path());
  { std::ofstream planted(active_model_path); planted << "{\"model_id\":\"unrelated\"}"; }
  Expect(support.PreparedModelSeed(state, "node-a") == std::optional<std::string>(contents),
         "shared metadata must not replace the trusted seed");
  support.ClearPreparedModelSeed(state, "node-a");
  Expect(!support.PreparedModelSeed(state, "node-a").has_value(),
         "a new bootstrap attempt must not reuse a stale receipt");

  // A node that is not the source node of a referenced model runs the copy in
  // its plane-shared disk, which the planner mounts at local_path.
  auto copy_state = BuildState((temp_root / "shared").string());
  copy_state.inference.runtime_engine = "llama.cpp";
  copy_state.bootstrap_model->materialization_mode = "reference";
  copy_state.bootstrap_model->local_path = "/models/source/model.gguf";
  copy_state.bootstrap_model->source_node_name = "source-node";
  support.PrepareBootstrapActiveModel(
    copy_state,
    "node-a",
    (temp_root / "shared" / "models" / "gguf" / "model.gguf").string());
  Expect(support.PreparedModelSeed(copy_state, "node-a").value().find(
             "\"runtime_model_path\": \"/models/source/model.gguf\"") != std::string::npos,
         "the copy of a referenced model must be read at local_path");
  copy_state.bootstrap_model->source_node_name = "node-a";
  support.PrepareBootstrapActiveModel(
    copy_state,
    "node-a",
    (temp_root / "shared" / "models" / "gguf" / "model.gguf").string());
  Expect(support.PreparedModelSeed(copy_state, "node-a").value().find(
             "\"runtime_model_path\": \"/workspace/shared/models/gguf/model.gguf\"") !=
             std::string::npos,
         "the source node keeps the shared-disk runtime path of a shared-disk target");

  auto vllm_state = BuildState((temp_root / "shared").string());
  vllm_state.inference.runtime_engine = "vllm";
  vllm_state.inference.kv_cache_dtype = "turboquant_k8v4";
  naim::TurboQuantFeatureSpec turboquant;
  turboquant.enabled = true;
  vllm_state.turboquant = turboquant;
  support.PrepareBootstrapActiveModel(
    vllm_state,
    "node-a",
    (temp_root / "shared" / "models" / "vllm" / "model").string());
  const auto vllm_contents = support.PreparedModelSeed(vllm_state, "node-a").value();
  Expect(
    vllm_contents.find("\"turboquant_enabled\": true") != std::string::npos,
    "PrepareBootstrapActiveModel should mark vLLM TurboQuant active");
  Expect(
    vllm_contents.find("\"active_cache_type_k\": \"turboquant_k8v4\"") != std::string::npos &&
      vllm_contents.find("\"active_cache_type_v\": \"turboquant_k8v4\"") != std::string::npos,
    "PrepareBootstrapActiveModel should store vLLM TurboQuant KV preset");

  fs::remove_all(temp_root, cleanup_error);

  std::cout << "ok: hostd-bootstrap-active-model-support-write-active-model\n";
  std::cout << "ok: hostd-bootstrap-active-model-support-trusted-receipt-binding\n";
  std::cout << "ok: hostd-bootstrap-active-model-support-vllm-turboquant\n";
  return 0;

}
