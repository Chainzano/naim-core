#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_compose_runtime_support.h"
#include "naim/host/app/hostd_desired_state_apply_plan_support.h"
#include "naim/host/app/hostd_desired_state_display_support.h"
#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/app/hostd_disk_runtime_support.h"
#include "naim/host/app/hostd_file_support.h"
#include "naim/planning/compose_renderer.h"
#include "naim/planning/execution_plan.h"
#include "naim/planning/planner.h"
#include "naim/state/demo_state.h"
#include "naim/state/state_json.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::NodeExecutionPlan FindPlan(
  const std::vector<naim::NodeExecutionPlan>& plans,
  const std::string& node_name) {
  for (const auto& plan : plans) {
    if (plan.node_name == node_name) {
      return plan;
    }
  }
  throw std::runtime_error("plan not found for node: " + node_name);
}

}  // namespace

int hostd_desired_state_apply_plan_support_tests() {
  const naim::hostd::HostdCommandSupport command_support;
  const naim::hostd::HostdDesiredStatePathSupport path_support;
  const naim::hostd::HostdFileSupport file_support;
  const naim::hostd::HostdPeerImageSupport peer_images(command_support);
  const naim::hostd::HostdComposeRuntimeSupport compose_support(command_support, peer_images);
  const naim::hostd::HostdDiskRuntimeSupport disk_support(
    command_support,
    path_support,
    file_support);
  const naim::hostd::HostdDesiredStateApplyPlanSupport support(
    command_support,
    compose_support,
    disk_support,
    file_support);

  {
    auto current = naim::BuildDemoState();
    naim::InstanceSpec app;
    app.name = "app-test";
    app.role = naim::InstanceRole::App;
    app.image = "registry.invalid/app@sha256:old";
    current.instances.push_back(app);
    auto desired = current;
    desired.instances.back().image = "registry.invalid/app@sha256:new";
    using Support = naim::hostd::HostdDesiredStateApplyPlanSupport;
    Expect(Support::AppImageUpdateTargets(current, desired) == std::vector<std::string>{"app-test"},
           "one application image update must have one exact service target");
    Expect(Support::AppImageUpdateTargets(current, current).empty(), "no change is not an image rollout");
    auto changed = desired;
    changed.inference.llama_ctx_size += 1;
    Expect(Support::AppImageUpdateTargets(current, changed).empty(), "model settings must use full guarded deployment");
    changed = desired;
    changed.instances.front().image += "-changed";
    Expect(Support::AppImageUpdateTargets(current, changed).empty(), "model image updates must use full guarded deployment");
    changed = desired;
    changed.instances.back().environment["CHANGED"] = "true";
    Expect(Support::AppImageUpdateTargets(current, changed).empty(), "application environment changes need full validation");
    changed = desired;
    changed.instances.back().command = "new command";
    Expect(Support::AppImageUpdateTargets(current, changed).empty(), "application command changes are not image-only");
    changed = desired;
    changed.instances.back().gpu_device = "0";
    Expect(Support::AppImageUpdateTargets(current, changed).empty(), "GPU admission cannot use image-only deployment");
    changed = desired;
    changed.post_deploy_script = "review.sh";
    Expect(Support::AppImageUpdateTargets(current, changed).empty(), "post-deployment actions must not be skipped");
    changed = desired;
    changed.instances.pop_back();
    Expect(Support::AppImageUpdateTargets(current, changed).empty(), "service removal needs full reconciliation");
  }

#if defined(__unix__) || defined(__APPLE__)
  {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / ("naim-app-image-test-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / "bin");
    const std::string old_path = std::getenv("PATH") ? std::getenv("PATH") : "";
    struct RestorePath {
      std::string value;
      fs::path root;
      ~RestorePath() { setenv("PATH", value.c_str(), 1); std::error_code error; fs::remove_all(root, error); }
    } restore{old_path, root};
    const auto status = root / "running";
    const auto calls = root / "calls";
    const auto docker = root / "bin/docker";
    file_support.WriteTextFile(docker.string(),
        "#!/bin/sh\n"
        "printf '%s\\n' \"$*\" >> " + command_support.ShellQuote(calls.string()) + "\n"
        "case \"$*\" in\n"
        "  *'ps --status running --services') cat " + command_support.ShellQuote(status.string()) + ";;\n"
        "  version|'compose version'|'image inspect '*|*'up -d --wait --wait-timeout 120 --no-deps '*) exit 0;;\n"
        "  *) exit 9;;\n"
        "esac\n");
    fs::permissions(docker, fs::perms::owner_all);
    setenv("PATH", ((root / "bin").string() + ":" + old_path).c_str(), 1);
    naim::NodeComposePlan plan;
    plan.plane_name = "test";
    plan.node_name = "node";
    naim::ComposeService model;
    model.name = "infer-test";
    model.image = "registry.invalid/model@sha256:unchanged";
    model.inference_component = naim::InferenceComponent::Model;
    naim::ComposeService app;
    app.name = "app-test";
    app.image = "registry.invalid/app@sha256:new";
    plan.services = {model, app};
    file_support.WriteTextFile((root / "docker-compose.yml").string(), naim::RenderComposeYaml(plan));
    file_support.WriteTextFile(status.string(), "");
    Expect(!support.ApplyAppImageUpdates(plan, (root / "docker-compose.yml").string(), {app.name},
        naim::hostd::ComposeMode::Exec), "a stopped model must retain the full guarded startup path");
    file_support.WriteTextFile(status.string(), "infer-test\n");
    Expect(support.ApplyAppImageUpdates(plan, (root / "docker-compose.yml").string(), {app.name},
        naim::hostd::ComposeMode::Exec), "a running plane can replace its application image alone");
    std::ifstream stream(calls);
    const std::string commands{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    Expect(commands.find("up -d --wait --wait-timeout 120 --no-deps app-test") != std::string::npos,
        "application startup must select one service and wait for its readiness");
    Expect(commands.find("model@sha256") == std::string::npos && commands.find("--remove-orphans") == std::string::npos,
        "an application update must not pull model images or remove other services");
    std::ifstream app_stream(root / "docker-compose.app-images.yml");
    const std::string app_yaml{std::istreambuf_iterator<char>(app_stream), std::istreambuf_iterator<char>()};
    Expect(app_yaml.find("infer-test:") == std::string::npos && app_yaml.find("model@sha256") == std::string::npos,
        "the application Compose file must not require unchanged model services or networks");
    std::ifstream full_stream(root / "docker-compose.yml");
    const std::string full_yaml{std::istreambuf_iterator<char>(full_stream), std::istreambuf_iterator<char>()};
    Expect(full_yaml == naim::RenderComposeYaml(plan), "the canonical artifact must match the applied state");
    bool refused = false;
    try { support.ApplyAppImageUpdates(plan, (root / "docker-compose.yml").string(), {model.name},
        naim::hostd::ComposeMode::Exec); } catch (const std::invalid_argument&) { refused = true; }
    Expect(refused, "the application path must refuse a model service target");
  }
#endif

  {
    naim::NodeComposePlan compose_plan;
    compose_plan.plane_name = "alpha";
    compose_plan.node_name = "node-a";
    naim::ComposeService infer_service;
    infer_service.environment["NAIM_INSTANCE_ROLE"] = "infer";
    naim::ComposeService worker_service;
    worker_service.environment["NAIM_INSTANCE_ROLE"] = "worker";
    naim::ComposeService app_service;
    app_service.environment["NAIM_INSTANCE_ROLE"] = "app";
    compose_plan.services = {infer_service, worker_service, app_service};
    Expect(
      support.ExpectedRuntimeStatusCountForComposePlan(compose_plan) == 2,
      "ExpectedRuntimeStatusCountForComposePlan should count infer and worker services only");
  }

  {
    namespace fs = std::filesystem;
    const fs::path temp_root =
      fs::temp_directory_path() /
      ("naim-hostd-desired-state-apply-plan-support-tests-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code cleanup_error;
    fs::remove_all(temp_root, cleanup_error);
    fs::create_directories(temp_root);

    const fs::path artifacts_root = temp_root / "artifacts";
    const std::string storage_root = "/mnt/test-storage";
    const std::optional<std::string> runtime_root = (temp_root / "runtime").string();

    const naim::DesiredState full_state =
      path_support.RebaseStateForRuntimeRoot(
        naim::BuildDemoState(),
        storage_root,
        runtime_root);
    const naim::DesiredState node_state = naim::SliceDesiredStateForNode(full_state, "node-a");
    const auto compose_plan = naim::FindNodeComposePlan(node_state, "node-a", {});
    Expect(compose_plan.has_value(), "demo node should have a compose plan");

    const auto execution_plan = FindPlan(
      naim::BuildNodeExecutionPlans(std::nullopt, node_state, artifacts_root.string()),
      "node-a");
    std::vector<std::string> phases;
    support.ApplyNodePlan(
      execution_plan,
      node_state,
      *compose_plan,
      storage_root,
      runtime_root,
      naim::hostd::ComposeMode::Skip,
      nullptr,
      [&](const std::string& phase,
          const std::string&,
          const std::string&,
          int,
          const std::string&,
          const std::string&) { phases.push_back(phase); });

    Expect(
      fs::exists(execution_plan.compose_file_path),
      "ApplyNodePlan should write the compose file");
    std::optional<std::string> runtime_config_path;
    for (const auto& operation : execution_plan.operations) {
      if (operation.kind == naim::HostOperationKind::WriteInferRuntimeConfig) {
        runtime_config_path = operation.target;
        break;
      }
    }
    Expect(runtime_config_path.has_value(), "demo node should have infer runtime config path");
    Expect(
      fs::exists(*runtime_config_path),
      "ApplyNodePlan should write the infer runtime config file");
    for (const auto& disk : node_state.disks) {
      Expect(fs::exists(disk.host_path), "ApplyNodePlan should realize desired disk paths");
    }
    Expect(
      std::find(phases.begin(), phases.end(), "rendering-runtime") != phases.end(),
      "ApplyNodePlan should publish rendering progress");
    Expect(
      std::find(phases.begin(), phases.end(), "starting-runtime") != phases.end(),
      "ApplyNodePlan should publish startup progress");

    fs::remove(execution_plan.compose_file_path);
    Expect(support.StopAndRemoveComposeArtifact(
               artifacts_root.string(), node_state.plane_name, "node-a",
               naim::hostd::ComposeMode::Skip),
           "lost compose artifact must be reconstructed for a stop operation");
    Expect(!fs::exists(execution_plan.compose_file_path),
           "reconstructed stop artifact must be removed after the operation");
    fs::remove_all(temp_root, cleanup_error);
  }

  std::cout << "ok: hostd-desired-state-apply-plan-support-runtime-status-count\n";
  std::cout << "ok: hostd-desired-state-apply-plan-support-apply-node-plan\n";
  return 0;

}
