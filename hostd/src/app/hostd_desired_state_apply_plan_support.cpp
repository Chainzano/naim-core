#include "naim/host/app/hostd_desired_state_apply_plan_support.h"

#include "naim/host/app/hostd_model_device_admission.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>

#include "naim/core/platform_compat.h"
#include "naim/planning/compose_renderer.h"
#include "naim/runtime/infer_runtime_config.h"
#include "naim/state/state_json.h"

namespace naim::hostd {

HostdDesiredStateApplyPlanSupport::HostdDesiredStateApplyPlanSupport(
    const HostdCommandSupport& command_support,
    const HostdComposeRuntimeSupport& compose_runtime_support,
    const HostdDiskRuntimeSupport& disk_runtime_support,
    const HostdFileSupport& file_support)
    : command_support_(command_support),
      compose_runtime_support_(compose_runtime_support),
      disk_runtime_support_(disk_runtime_support),
      file_support_(file_support) {}

std::vector<std::string> HostdDesiredStateApplyPlanSupport::AppImageUpdateTargets(
    const DesiredState& current, const DesiredState& desired) {
  if (current.instances.size() != desired.instances.size() || desired.post_deploy_script.has_value())
    return {};
  auto normalized = desired;
  std::vector<std::string> targets;
  for (std::size_t i = 0; i < normalized.instances.size(); ++i) {
    auto& next = normalized.instances[i];
    const auto& previous = current.instances[i];
    if (next.role != InstanceRole::App || next.image == previous.image) continue;
    if (previous.role != InstanceRole::App || next.name != previous.name ||
        next.image.empty() || next.gpu_device.has_value() || !next.app_model_mounts.empty())
      return {};
    targets.push_back(next.name);
    next.image = previous.image;
  }
  // Any other change, including model, disk, permission, command or environment
  // changes, must use the full guarded runtime deployment.
  if (targets.empty() || SerializeDesiredStateJson(normalized) != SerializeDesiredStateJson(current))
    return {};
  return targets;
}

bool HostdDesiredStateApplyPlanSupport::ApplyAppImageUpdates(
    const NodeComposePlan& compose_plan,
    const std::string& compose_file_path,
    const std::vector<std::string>& targets,
    ComposeMode compose_mode,
    const HostdPeerImageSupport::Source* peer_images) const {
  if (targets.empty()) throw std::invalid_argument("app image update needs exact targets");
  const std::set<std::string> selected(targets.begin(), targets.end());
  if (selected.size() != targets.size()) throw std::invalid_argument("duplicate app image update target");
  auto app_plan = compose_plan;
  std::erase_if(app_plan.services, [&](const auto& service) { return !selected.contains(service.name); });
  if (app_plan.services.size() != selected.size())
    throw std::invalid_argument("app image update target is absent from its compose plan");
  for (const auto& service : app_plan.services) {
    if (service.inference_component != InferenceComponent::None ||
        service.voice_maker_component != VoiceMakerComponent::None || service.gpu_device.has_value())
      throw std::invalid_argument("app image update cannot start a model service");
  }
  const auto app_file = std::filesystem::path(compose_file_path).parent_path() / "docker-compose.app-images.yml";
  if (compose_mode == ComposeMode::Exec) {
    // A cold or partly stopped plane must use the full startup and model guards.
    if (!std::filesystem::is_regular_file(compose_file_path)) return false;
    const auto output = command_support_.RunCommandCapture(
        command_support_.ResolvedDockerComposeCommand() + " -f " +
        command_support_.ShellQuote(compose_file_path) + " ps --status running --services");
    std::istringstream lines(output);
    std::set<std::string> running;
    for (std::string name; std::getline(lines, name);) running.insert(command_support_.Trim(name));
    for (const auto& service : compose_plan.services) {
      if (!selected.contains(service.name) && !running.contains(service.name)) return false;
    }
  }
  // The dependencies are already running. Keep them out of this Compose file so
  // unused model networks are not created or required during application updates.
  for (auto& service : app_plan.services) service.depends_on.clear();
  app_plan.model_control_seeds.clear();
  file_support_.WriteTextFile(app_file.string(), RenderComposeYaml(app_plan));
  compose_runtime_support_.EnsureComposeImagesAvailable(app_plan, compose_mode, peer_images);
  std::string command = "up -d --wait --wait-timeout 120 --no-deps";
  for (const auto& target : targets) command += " " + command_support_.ShellQuote(target);
  // No model service is selected, no dependency is started, and no orphan is removed.
  compose_runtime_support_.RunComposeCommand(app_file.string(), command, compose_mode);
  // Keep the canonical artifact in step with the applied state after readiness.
  file_support_.WriteTextFile(compose_file_path, RenderComposeYaml(compose_plan));
  return true;
}

void HostdDesiredStateApplyPlanSupport::PrepareModelState(
    const NodeComposePlan& compose_plan, ComposeMode compose_mode) const {
  compose_runtime_support_.PrepareModelState(compose_plan, compose_mode);
}

void HostdDesiredStateApplyPlanSupport::ApplyNodePlan(
    const naim::NodeExecutionPlan& plan,
    const naim::DesiredState& desired_node_state,
    const naim::NodeComposePlan& compose_plan,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    ComposeMode compose_mode,
    HostdBackend* backend,
    const ProgressPublisher& publish_progress,
    const HostdPeerImageSupport::Source* peer_images) const {
  std::cout << "applying node=" << plan.node_name << "\n";
  std::cout << "compose=" << plan.compose_file_path << "\n";

  auto maybe_publish_progress =
      [&](const std::string& phase,
          const std::string& title,
          const std::string& detail,
          int percent) {
        if (publish_progress) {
          publish_progress(
              phase,
              title,
              detail,
              percent,
              desired_node_state.plane_name,
              plan.node_name);
        }
      };

  auto apply_operation = [&](const naim::HostOperation& operation) {
    switch (operation.kind) {
      case naim::HostOperationKind::EnsureDisk: {
        const auto disk =
            disk_runtime_support_.FindDiskInStateByKey(
                std::optional<naim::DesiredState>(desired_node_state),
                operation.target);
        if (!disk.has_value()) {
          throw std::runtime_error(
              "missing desired disk for ensure operation '" + operation.target + "'");
        }
        const auto realized_state =
            disk_runtime_support_.EnsureDesiredDiskRuntimeState(
                *disk,
                operation.target,
                storage_root,
                runtime_root);
        if (backend != nullptr) {
          backend->UpsertDiskRuntimeState(realized_state);
        }
        PrintOperationApplied(operation, "applied");
        break;
      }
      case naim::HostOperationKind::RemoveDisk: {
        const auto disk_key = disk_runtime_support_.SplitDiskKey(operation.target);
        const std::string& disk_name = disk_key.first;
        const std::string& disk_node_name = disk_key.second;
        const auto runtime_state =
            backend == nullptr ? std::nullopt
                               : backend->LoadDiskRuntimeState(disk_name, disk_node_name);
        const bool is_plane_shared_disk = std::any_of(
            desired_node_state.disks.begin(),
            desired_node_state.disks.end(),
            [&](const naim::DiskSpec& disk) {
              return disk.name == disk_name &&
                     disk.node_name == disk_node_name &&
                     disk.kind == naim::DiskKind::PlaneShared;
            });
        const bool delegated_shared_remove =
            is_plane_shared_disk &&
            disk_node_name != desired_node_state.inference.primary_infer_node;
        bool removed = false;
        const bool mounted_now =
            !runtime_state.has_value()
                ? false
                : !runtime_state->mount_point.empty() &&
                      runtime_state->runtime_state == "mounted";
        if (naim::platform::HasElevatedPrivileges() &&
            (mounted_now ||
             (runtime_state.has_value() &&
              (runtime_state->runtime_state == "mounted" ||
               !runtime_state->loop_device.empty() ||
               !runtime_state->image_path.empty())))) {
          naim::DiskRuntimeState effective_state;
          if (runtime_state.has_value()) {
            effective_state = *runtime_state;
          } else {
            effective_state.disk_name = disk_name;
            effective_state.plane_name = plan.plane_name;
            effective_state.node_name = disk_node_name;
            effective_state.mount_point = operation.details;
            effective_state.runtime_state = "mounted";
            effective_state.status_message = "runtime state recovered from live mount";
          }
          if (effective_state.plane_name.empty()) {
            effective_state.plane_name = plan.plane_name;
          }
          if (effective_state.node_name.empty()) {
            effective_state.node_name = disk_node_name;
          }
          removed = true;
          if (!delegated_shared_remove) {
            disk_runtime_support_.RemoveRealDiskMount(effective_state, runtime_root);
          }
          auto removed_state = effective_state;
          removed_state.runtime_state = "removed";
          removed_state.status_message =
              delegated_shared_remove
                  ? "plane-shared disk removal delegated to primary infer node"
                  : "managed disk mount removed; image retained for recovery";
          removed_state.loop_device.clear();
          removed_state.mount_point = operation.details;
          if (backend != nullptr) {
            backend->UpsertDiskRuntimeState(removed_state);
          }
        } else {
          RemoveDiskDirectory(operation.details, runtime_root);
          removed = runtime_root.has_value();
        }
        PrintOperationApplied(operation, removed ? "applied" : "skipped");
        break;
      }
      case naim::HostOperationKind::EnsureService:
      case naim::HostOperationKind::RemoveService:
        PrintOperationApplied(operation, "planned");
        break;
      case naim::HostOperationKind::WriteInferRuntimeConfig:
        if (compose_mode == ComposeMode::Exec) {
          // The private helper writes the trusted config at ComposeUp. Never
          // follow a legacy user-owned shared metadata path as host root.
          PrintOperationApplied(operation, "staged-private-runtime");
          break;
        }
        maybe_publish_progress(
            "rendering-runtime",
            "Rendering runtime",
            "Writing infer runtime configuration.",
            84);
        file_support_.EnsureParentDirectory(operation.target);
        file_support_.WriteTextFile(
            operation.target,
            operation.details.empty()
                ? naim::RenderInferRuntimeConfigJson(desired_node_state)
                : naim::RenderInferRuntimeConfigJsonForInstance(
                      desired_node_state, operation.details));
        PrintOperationApplied(operation, "applied");
        break;
      case naim::HostOperationKind::RemoveInferRuntimeConfig:
        if (compose_mode == ComposeMode::Exec) {
          PrintOperationApplied(operation, "private-runtime-retained");
          break;
        }
        file_support_.RemoveFileIfExists(operation.target);
        PrintOperationApplied(operation, "applied");
        break;
      case naim::HostOperationKind::WriteComposeFile:
        maybe_publish_progress(
            "rendering-runtime",
            "Rendering runtime",
            "Writing docker compose plan for the node.",
            88);
        file_support_.WriteTextFile(operation.target, naim::RenderComposeYaml(compose_mode == ComposeMode::Exec
            ? HostdModelDeviceAdmission{}.Admit(compose_plan) : compose_plan));
        PrintOperationApplied(operation, "applied");
        break;
      case naim::HostOperationKind::RemoveComposeFile:
        file_support_.RemoveFileIfExists(operation.target);
        PrintOperationApplied(operation, "applied");
        break;
      case naim::HostOperationKind::ComposeUp:
        maybe_publish_progress(
            "starting-runtime",
            "Starting runtime",
            "Starting infer and worker services on the node.",
            92);
        compose_runtime_support_.EnsureComposeImagesAvailable(
            compose_plan, compose_mode, peer_images);
        compose_runtime_support_.EnsureComposeMeshNetworkAvailable(compose_plan, compose_mode);
        compose_runtime_support_.RunComposeCommand(operation.target, "up -d", compose_mode);
        compose_runtime_support_.DelegateSkillRunnerCgroups(compose_plan, compose_mode);
        PrintOperationApplied(
            operation,
            compose_mode == ComposeMode::Exec ? "applied" : "skipped");
        break;
      case naim::HostOperationKind::ComposeDown:
        StopAndRemoveComposeArtifact(
            std::filesystem::path(operation.target).parent_path().parent_path().parent_path().string(),
            plan.plane_name, plan.node_name, compose_mode);
        PrintOperationApplied(
            operation,
            compose_mode == ComposeMode::Exec ? "applied" : "skipped");
        break;
    }
  };

  for (const auto& operation : plan.operations) {
    if (operation.kind == naim::HostOperationKind::ComposeDown ||
        operation.kind == naim::HostOperationKind::RemoveComposeFile) {
      apply_operation(operation);
    }
  }
  for (const auto& operation : plan.operations) {
    if (operation.kind == naim::HostOperationKind::ComposeDown ||
        operation.kind == naim::HostOperationKind::RemoveComposeFile ||
        operation.kind == naim::HostOperationKind::ComposeUp) {
      continue;
    }
    apply_operation(operation);
  }
  for (const auto& operation : plan.operations) {
    if (operation.kind == naim::HostOperationKind::ComposeUp) {
      apply_operation(operation);
    }
  }

  if (IsDesiredNodeStateEmpty(desired_node_state)) {
    compose_runtime_support_.RemoveComposeMeshNetworkIfUnused(plan.plane_name, compose_mode);
  }
}

std::size_t HostdDesiredStateApplyPlanSupport::ExpectedRuntimeStatusCountForComposePlan(
    const naim::NodeComposePlan& compose_plan) const {
  std::size_t count = 0;
  for (const auto& service : compose_plan.services) {
    const auto role_it = service.environment.find("NAIM_INSTANCE_ROLE");
    if (role_it == service.environment.end()) {
      continue;
    }
    if (role_it->second == "infer" || role_it->second == "worker") {
      ++count;
    }
  }
  return count;
}

bool HostdDesiredStateApplyPlanSupport::StopAndRemoveComposeArtifact(
    const std::string& artifacts_root,
    const std::string& plane_name,
    const std::string& node_name,
    ComposeMode compose_mode) const {
  const std::filesystem::path compose_file_path =
      std::filesystem::path(artifacts_root) / plane_name / node_name /
      "docker-compose.yml";
  if (!std::filesystem::exists(compose_file_path)) {
    naim::NodeComposePlan stopped_plan;
    stopped_plan.plane_name = plane_name;
    stopped_plan.node_name = node_name;
    file_support_.WriteTextFile(compose_file_path.string(), naim::RenderComposeYaml(stopped_plan));
  }
  compose_runtime_support_.RunComposeCommand(
      compose_file_path.string(),
      "down",
      compose_mode);
  file_support_.RemoveFileIfExists(compose_file_path.string());
  compose_runtime_support_.RemoveComposeMeshNetworkIfUnused(plane_name, compose_mode);
  return true;
}

bool HostdDesiredStateApplyPlanSupport::IsDesiredNodeStateEmpty(
    const naim::DesiredState& state) {
  return state.disks.empty() && state.instances.empty();
}

void HostdDesiredStateApplyPlanSupport::PrintOperationApplied(
    const naim::HostOperation& operation,
    const std::string& status) const {
  std::cout << "[" << status << "] " << naim::ToString(operation.kind)
            << " " << operation.target;
  if (!operation.details.empty()) {
    std::cout << " :: " << operation.details;
  }
  std::cout << "\n";
}

bool HostdDesiredStateApplyPlanSupport::IsUnderRoot(
    const std::filesystem::path& path,
    const std::optional<std::string>& runtime_root) const {
  if (!runtime_root.has_value()) {
    return false;
  }

  const std::filesystem::path normalized_path = path.lexically_normal();
  const std::filesystem::path normalized_root =
      std::filesystem::path(*runtime_root).lexically_normal();
  const auto path_text = normalized_path.generic_string();
  const auto root_text = normalized_root.generic_string();

  if (root_text == "/") {
    return !path_text.empty() && path_text.front() == '/';
  }

  return path_text == root_text ||
         (path_text.size() > root_text.size() &&
          path_text.compare(0, root_text.size(), root_text) == 0 &&
          path_text[root_text.size()] == '/');
}

void HostdDesiredStateApplyPlanSupport::RemoveDiskDirectory(
    const std::string& path,
    const std::optional<std::string>& runtime_root) const {
  const std::filesystem::path disk_path(path);
  if (!IsUnderRoot(disk_path, runtime_root)) {
    return;
  }
  if (HostdDiskRuntimeSupport::DirectoryHasManagedDiskPayload(disk_path)) {
    throw std::runtime_error(
        "managed disk path contains data and cannot be removed: '" + path + "'");
  }

  std::error_code error;
  std::filesystem::remove_all(disk_path, error);
  if ((error == std::errc::permission_denied ||
       error == std::errc::operation_not_permitted) &&
      std::filesystem::exists(disk_path) &&
      disk_path.has_parent_path()) {
    const std::filesystem::path parent = disk_path.parent_path();
    const std::string helper_image = "naim/base-runtime:dev";
    const std::string docker = command_support_.ResolvedDockerCommand();
    if (!command_support_.RunCommandOk(
            docker + " image inspect " + command_support_.ShellQuote(helper_image) +
            " >/dev/null 2>&1")) {
      command_support_.RunCommandOk(
          docker + " pull " + command_support_.ShellQuote(helper_image) +
          " >/dev/null 2>&1");
    }
    const std::string helper_command =
        docker + " run --rm --user 0:0" +
        " -v " + command_support_.ShellQuote(parent.string() + ":/cleanup-parent") +
        " --entrypoint /bin/rm " + command_support_.ShellQuote(helper_image) +
        " -rf -- " +
        command_support_.ShellQuote("/cleanup-parent/" + disk_path.filename().string());
    if (command_support_.RunCommandOk(helper_command)) {
      error.clear();
      std::filesystem::remove_all(disk_path, error);
    }
  }
  if (error) {
    throw std::runtime_error(
        "failed to remove managed disk path '" + path + "': " + error.message());
  }
}

}  // namespace naim::hostd
