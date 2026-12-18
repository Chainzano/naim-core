#include "naim/host/app/hostd_compose_runtime_support.h"

#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#if defined(__linux__)
#include <sys/stat.h>
#endif

#include "naim/core/platform_compat.h"
#include "naim/host/app/hostd_repo_root_support.h"
#include "naim/security/crypto_utils.h"

namespace naim::hostd {

void HostdComposeRuntimeSupport::RequireTrustedRuntimeProgram(
    const std::filesystem::path& path) const {
#if defined(__linux__)
  if (!path.is_absolute()) throw std::runtime_error("runtime security program path is invalid");
  std::filesystem::path current = "/";
  for (const auto& part : path.relative_path()) {
    current /= part;
    struct stat state{};
    if (::lstat(current.c_str(), &state) != 0 || state.st_uid != 0 ||
        (state.st_mode & 0022) != 0 || S_ISLNK(state.st_mode) ||
        (current == path ? !S_ISREG(state.st_mode) : !S_ISDIR(state.st_mode))) {
      throw std::runtime_error("runtime security program is not operator controlled");
    }
  }
#else
  (void)path;
  throw std::runtime_error("isolated voice networks require the Linux host runtime");
#endif
}

std::string HostdComposeRuntimeSupport::RuntimeNetworkCommand() const {
  const auto& commands = command_support_;
  const auto interpreter = std::filesystem::canonical("/usr/bin/python3");
  RequireTrustedRuntimeProgram(interpreter);
  RequireTrustedRuntimeProgram(kRuntimeNetworkProgram);
  return commands.ShellQuote(interpreter.string()) + " -I " +
         commands.ShellQuote(kRuntimeNetworkProgram);
}

std::vector<std::string> HostdComposeRuntimeSupport::ModelBoundaryCommands(
    const NodeComposePlan& compose_plan, const std::string& operation) const {
  const auto& commands = command_support_;
  std::vector<std::string> result;
  auto seeds = nlohmann::json::array();
  for (const auto& seed : compose_plan.model_control_seeds)
    seeds.push_back({{"target_root", seed.target_root}, {"active_model_json", seed.active_model_json},
                     {"runtime_configs", seed.runtime_configs}});
  for (const auto* purpose : {"voice-model", "inference-model"}) {
    auto mounts = nlohmann::json::array();
    bool needed = false;
    for (const auto& service : compose_plan.services) {
      const bool voice = service.voice_maker_component != naim::VoiceMakerComponent::None;
      const bool inference = service.inference_component != naim::InferenceComponent::None;
      if ((std::string_view(purpose) == "voice-model" && !voice) ||
          (std::string_view(purpose) == "inference-model" && !inference)) continue;
      needed = true;
      if (service.inference_component == naim::InferenceComponent::Interaction) continue;
      const auto component = service.voice_maker_component == naim::VoiceMakerComponent::Gateway
          ? "gateway" : "model";
      for (const auto& volume : service.volumes)
        mounts.push_back({{"component", component}, {"path", volume.source},
                          {"read_only", volume.read_only}});
    }
    if (!needed) continue;
    const auto name = "naim-" + compose_plan.plane_name + "-" + purpose + "-private-mesh-v1";
    const auto command = RuntimeNetworkCommand() + " " +
        commands.ShellQuote(name) + " --purpose " + purpose + " " + operation + " --plane " +
        commands.ShellQuote(compose_plan.plane_name) + " --mounts-json " +
        commands.ShellQuote(mounts.dump()) + " --control-seeds-json " +
        commands.ShellQuote(std::string_view(purpose) == "inference-model" ? seeds.dump() : "[]");
    result.push_back(command);
  }
  return result;
}

std::string HostdComposeRuntimeSupport::ComposeContainerName(
    const std::string& plane_name, const std::string& node_name,
    const std::string& service_name) {
  // The project name is the `name:` of the compose file (RenderComposeYaml).
  return "naim-" + plane_name + "-" + node_name + "-" + service_name + "-1";
}

std::optional<std::string> HostdComposeRuntimeSupport::DelegateSkillRunnerCgroup(
    const std::string& container) const {
  try {
    const auto interpreter = std::filesystem::canonical("/usr/bin/python3");
    RequireTrustedRuntimeProgram(interpreter);
    RequireTrustedRuntimeProgram(kSkillRunnerCgroupProgram);
    const auto command = command_support_.ShellQuote(interpreter.string()) + " -I " +
                         command_support_.ShellQuote(kSkillRunnerCgroupProgram) + " " +
                         command_support_.ShellQuote(container) + " 2>&1";
    int status = 0;
    const auto output = command_support_.RunCommandCapture(command, &status);
    if (status == 0) return std::nullopt;
    return "helper exit " + std::to_string(status) + ": " +
           command_support_.Trim(output).substr(0, 500);
  } catch (const std::exception& error) {
    return std::string(error.what());
  }
}

std::optional<std::string> HostdComposeRuntimeSupport::RestoreModelNetworkGuards(
    const bool from_docker) const {
  // Only root can make the guards, and only root hostd makes model networks.
  if (!naim::platform::HasElevatedPrivileges() ||
      !std::filesystem::exists(kRuntimeNetworkProgram)) {
    return std::nullopt;
  }
  try {
    const auto command = RuntimeNetworkCommand() + " --restore-guards" +
                         (from_docker ? " --from-docker" : "") + " 2>&1";
    int status = 0;
    const auto output = command_support_.RunCommandCapture(command, &status);
    if (status == 0) return std::nullopt;
    return "guard restore exit " + std::to_string(status) + ": " +
           command_support_.Trim(output).substr(0, 500);
  } catch (const std::exception& error) {
    return std::string(error.what());
  }
}

void HostdComposeRuntimeSupport::DelegateSkillRunnerCgroups(
    const NodeComposePlan& compose_plan, ComposeMode compose_mode) const {
  if (compose_mode != ComposeMode::Exec) return;
  for (const auto& service : compose_plan.services) {
    if (!service.program_sandbox) continue;
    const auto container =
        ComposeContainerName(compose_plan.plane_name, compose_plan.node_name, service.name);
    if (const auto error = DelegateSkillRunnerCgroup(container); error.has_value()) {
      std::cerr << "[hostd] skill-runner cgroup delegation failed for " << container << ": "
                << *error << "\n";
    }
  }
}

HostdComposeRuntimeSupport::HostdComposeRuntimeSupport(
    const HostdCommandSupport& command_support,
    const HostdPeerImageSupport& peer_image_support)
    : command_support_(command_support), peer_image_support_(peer_image_support) {}

std::string HostdComposeRuntimeSupport::EffectiveComposeSubcommand(
    const std::string& subcommand) {
  if (subcommand == "up -d") {
    // Compose already recreates services whose effective configuration or
    // image changed. Forcing every service down on an unrelated plane update
    // turns an app-only rollout into a full model/runtime outage.
    return subcommand + " --remove-orphans";
  }
  if (subcommand == "down") {
    // After hostd replacement, the recovered plan can have no services.
    // Stop all containers owned by this Compose project, including old services.
    return "down --remove-orphans";
  }
  return subcommand;
}

std::string HostdComposeRuntimeSupport::PlaneMeshNetworkName(
    const std::string& plane_name) const {
  return "naim-" + plane_name + "-mesh";
}

void HostdComposeRuntimeSupport::EnsureComposeMeshNetworkAvailable(
    const naim::NodeComposePlan& compose_plan,
    ComposeMode compose_mode) const {
  if (compose_mode != ComposeMode::Exec) {
    return;
  }
  const std::string network_name = PlaneMeshNetworkName(compose_plan.plane_name);
  const std::string inspect_command =
      command_support_.ResolvedDockerCommand() + " network inspect " +
      command_support_.ShellQuote(network_name) + " >/dev/null 2>&1";
  if (!command_support_.RunCommandOk(inspect_command)) {
    const auto create_command = command_support_.ResolvedDockerCommand() + " network create " +
        command_support_.ShellQuote(network_name) + " >/dev/null";
    if (!command_support_.RunCommandOk(create_command))
      throw std::runtime_error("failed to create compose mesh network: " + network_name);
  }
  for (const auto& command : ModelBoundaryCommands(compose_plan, "--ensure")) {
    if (!command_support_.RunCommandOk(command))
      throw std::runtime_error("model network admission failed; runtime was not started");
  }
}

void HostdComposeRuntimeSupport::PrepareModelState(
    const NodeComposePlan& compose_plan, ComposeMode compose_mode) const {
  if (compose_mode != ComposeMode::Exec) return;
  for (const auto& command : ModelBoundaryCommands(compose_plan, "--prepare-model-state")) {
    if (!command_support_.RunCommandOk(command))
      throw std::runtime_error("private model state admission failed; runtime was not started");
  }
}

void HostdComposeRuntimeSupport::RemoveComposeMeshNetworkIfUnused(
    const std::string& plane_name,
    ComposeMode compose_mode) const {
  if (compose_mode != ComposeMode::Exec) {
    return;
  }
  // The helper binds cleanup to its root-owned admission and immutable Docker
  // network ID. It removes that network first and retains the guard on failure.
  for (const auto* purpose : {"voice-model", "inference-model"}) {
    const auto model_name = "naim-" + plane_name + "-" + purpose + "-private-mesh-v1";
    const auto inspect_model = command_support_.ResolvedDockerCommand() + " network inspect " +
        command_support_.ShellQuote(model_name) + " >/dev/null 2>&1";
    const auto admission = std::filesystem::path("/run/naim/runtime-networks") /
        (naim::ComputeSha256Hex(model_name) + ".json");
    if (command_support_.RunCommandOk(inspect_model) || std::filesystem::exists(admission)) {
      const auto cleanup = RuntimeNetworkCommand() + " " +
          command_support_.ShellQuote(model_name) + " --purpose " + purpose + " --remove";
      if (!command_support_.RunCommandOk(cleanup))
        throw std::runtime_error("model network cleanup failed; its guard was retained");
    }
  }
  const std::string network_name = PlaneMeshNetworkName(plane_name);
  const std::string inspect_command =
      command_support_.ResolvedDockerCommand() + " network inspect " +
      command_support_.ShellQuote(network_name) + " >/dev/null 2>&1";
  if (!command_support_.RunCommandOk(inspect_command)) {
    return;
  }
  const std::string attached_count_command =
      command_support_.ResolvedDockerCommand() + " network inspect " +
      command_support_.ShellQuote(network_name) +
      " --format '{{len .Containers}}' 2>/dev/null";
  const std::string attached_count =
      command_support_.Trim(command_support_.RunCommandCapture(attached_count_command));
  if (!attached_count.empty() && attached_count != "0") {
    return;
  }
  const std::string remove_command =
      command_support_.ResolvedDockerCommand() + " network rm " +
      command_support_.ShellQuote(network_name) + " >/dev/null 2>&1";
  command_support_.RunCommandOk(remove_command);
}

void HostdComposeRuntimeSupport::RunComposeCommand(
    const std::string& compose_file_path,
    const std::string& subcommand,
    ComposeMode compose_mode) const {
  if (compose_mode == ComposeMode::Skip) {
    return;
  }

  const std::string effective_subcommand = EffectiveComposeSubcommand(subcommand);
  const std::string command =
      command_support_.ResolvedDockerComposeCommand() + " -f " +
      command_support_.ShellQuote(compose_file_path) + " " + effective_subcommand;
  const int rc = std::system(command.c_str());
  if (rc != 0) {
    throw std::runtime_error(
        "compose command failed with exit code " + std::to_string(rc) + ": " + command);
  }
}

bool HostdComposeRuntimeSupport::DockerImageExists(const std::string& image) const {
  return command_support_.RunCommandOk(
      command_support_.ResolvedDockerCommand() + " image inspect " +
      command_support_.ShellQuote(image) + " >/dev/null 2>&1");
}

bool HostdComposeRuntimeSupport::LocalRuntimeBinaryExists(
    const std::filesystem::path& repo_root,
    const std::string& image) const {
  if (image == "naim/infer-runtime:dev") {
    return std::filesystem::exists(repo_root / "build" / "linux" / "x64" / "naim-inferctl") &&
           TurboQuantRuntimeBinaryExists(repo_root, image);
  }
  if (image == "naim/worker-runtime:dev") {
    return std::filesystem::exists(repo_root / "build" / "linux" / "x64" / "naim-workerd") &&
           TurboQuantRuntimeBinaryExists(repo_root, image);
  }
  if (image == "naim/skills-runtime:dev") {
    return std::filesystem::exists(repo_root / "build" / "linux" / "x64" / "naim-skillsd") &&
           std::filesystem::exists(repo_root / "build" / "linux" / "x64" / "naim-officed");
  }
  if (image == "naim/webgateway-runtime:dev") {
    return std::filesystem::exists(repo_root / "build" / "linux" / "x64" / "naim-webgatewayd");
  }
  if (image == "naim/interaction-runtime:dev") {
    return std::filesystem::exists(repo_root / "build" / "linux" / "x64" / "naim-interactiond");
  }
  return true;
}

bool HostdComposeRuntimeSupport::TurboQuantRuntimeBinaryExists(
    const std::filesystem::path& repo_root,
    const std::string& image) const {
  if (image == "naim/infer-runtime:dev") {
    return std::filesystem::exists(
        repo_root / "build-turboquant" / "linux" / "x64" / "bin" / "llama-server");
  }
  return true;
}

void HostdComposeRuntimeSupport::EnsureLocalRuntimeBinary(
    const std::filesystem::path& repo_root,
    const std::string& image,
    const bool force_rebuild) const {
  if (!force_rebuild && LocalRuntimeBinaryExists(repo_root, image)) {
    return;
  }

  HostdCommandSupport::EnvPack env;

  // auto choosing backend
  // force disable all supported backends to force cmake to choose best position for this node.
  env.push_back({"NAIM_ENABLE_VULKAN", "OFF"});
  env.push_back({"NAIM_ENABLE_CUDA", "OFF"});
  env.push_back({"NAIM_ENABLE_ROCM", "OFF"});

  const std::filesystem::path build_script = repo_root / "scripts" / "build-target.sh";
  if (!std::filesystem::exists(build_script)) {
    throw std::runtime_error(
        "runtime image requires local binary, but build-target.sh is unavailable");
  }

  const std::string command =
      "cd " + command_support_.ShellQuote(repo_root.string()) +
      " && " + command_support_.ShellQuote(build_script.string()) + " linux x64 Debug";
  if (!command_support_.RunCommandOk(command, env)) {
    throw std::runtime_error(
        "failed to auto-build local naim binaries required for " + image + " cmd " + command);
  }

  if (!TurboQuantRuntimeBinaryExists(repo_root, image)) {
    const std::filesystem::path turboquant_script =
        repo_root / "scripts" / "build-turboquant-runtime.sh";
    if (!std::filesystem::exists(turboquant_script)) {
      throw std::runtime_error(
          "runtime image requires turboquant binary, but build-turboquant-runtime.sh is unavailable");
    }
    const std::string turboquant_command =
        "cd " + command_support_.ShellQuote(repo_root.string()) +
        " && " + command_support_.ShellQuote(turboquant_script.string()) + " linux x64 Debug";
    if (!command_support_.RunCommandOk(turboquant_command, env)) {
      throw std::runtime_error(
          "failed to auto-build local turboquant binaries required for " + image + " cmd: " + turboquant_command);
    }
  }

  if (!LocalRuntimeBinaryExists(repo_root, image)) {
    throw std::runtime_error(
        "local runtime binary is still missing after build for " + image);
  }
}

void HostdComposeRuntimeSupport::BuildNaimRuntimeImage(
    const std::filesystem::path& repo_root,
    const std::string& image) const {
  const std::string repo_root_quoted = command_support_.ShellQuote(repo_root.string());
  const std::string docker = command_support_.ResolvedDockerCommand();

  auto build_base = [&]() {
    const std::string command =
        docker + " build -f " +
        command_support_.ShellQuote((repo_root / "runtime" / "base" / "Dockerfile").string()) +
        " -t " + command_support_.ShellQuote("naim/base-runtime:dev") + " " + repo_root_quoted;
    if (!command_support_.RunCommandOk(command)) {
      throw std::runtime_error("failed to auto-build naim/base-runtime:dev");
    }
  };

  auto build_runtime = [&](const std::string& dockerfile, const std::string& target_image) {
    const std::string command =
        docker + " build " +
        " -f " + command_support_.ShellQuote((repo_root / dockerfile).string()) +
        " -t " + command_support_.ShellQuote(target_image) + " " + repo_root_quoted;
    if (!command_support_.RunCommandOk(command)) {
      throw std::runtime_error("failed to auto-build " + target_image);
    }
  };

  if (image == "naim/base-runtime:dev") {
    build_base();
    return;
  }
  if (image == "naim/infer-runtime:dev") {
    if (!DockerImageExists("naim/base-runtime:dev")) {
      build_base();
    }
    EnsureLocalRuntimeBinary(repo_root, image, true);
    build_runtime("runtime/infer/Dockerfile", image);
    return;
  }
  if (image == "naim/worker-runtime:dev") {
    if (!DockerImageExists("naim/base-runtime:dev")) {
      build_base();
    }
    EnsureLocalRuntimeBinary(repo_root, image, true);
    build_runtime("runtime/worker/Dockerfile", image);
    return;
  }
  if (image == "naim/skills-runtime:dev") {
    if (!DockerImageExists("naim/base-runtime:dev")) {
      build_base();
    }
    EnsureLocalRuntimeBinary(repo_root, image, true);
    build_runtime("runtime/skills/Dockerfile", image);
    return;
  }
  if (image == "naim/webgateway-runtime:dev") {
    if (!DockerImageExists("naim/base-runtime:dev")) {
      build_base();
    }
    EnsureLocalRuntimeBinary(repo_root, image, true);
    build_runtime("runtime/browsing/Dockerfile", image);
    return;
  }
  if (image == "naim/interaction-runtime:dev") {
    if (!DockerImageExists("naim/base-runtime:dev")) {
      build_base();
    }
    EnsureLocalRuntimeBinary(repo_root, image, true);
    build_runtime("runtime/interaction/Dockerfile", image);
    return;
  }
  if (image == "naim/skill-runner:dev") {
    build_runtime("runtime/skill-runner/Dockerfile", image);
    return;
  }
  if (image == "naim/outbound-broker:dev") {
    build_runtime("runtime/egress/Dockerfile", image);
    return;
  }
  if (image == "naim/maglev-service:dev") {
    if (!DockerImageExists("naim/base-runtime:dev")) {
      build_base();
    }
    build_runtime("runtime/maglev-service/Dockerfile", image);
    return;
  }
  if (image == "naim/web-ui:dev") {
    const std::string command =
        docker + " build -f " +
        command_support_.ShellQuote((repo_root / "runtime" / "web-ui" / "Dockerfile").string()) +
        " -t " + command_support_.ShellQuote(image) + " " + repo_root_quoted;
    if (!command_support_.RunCommandOk(command)) {
      throw std::runtime_error("failed to auto-build " + image);
    }
    return;
  }

  throw std::runtime_error("unsupported auto-build image '" + image + "'");
}

void HostdComposeRuntimeSupport::EnsureImageAvailable(
    const std::string& image,
    const HostdPeerImageSupport::Source* peer_source,
    const std::optional<std::filesystem::path>& registry_config_dir) const {
  static std::set<std::string> ensured_images;
  if (image.empty()) {
    return;
  }
  if (image.rfind("naim/", 0) == 0 && image.ends_with(":dev")) {
    if (const auto repo_root = repo_root_support_.DetectNaimRepoRoot(); repo_root.has_value()) {
      if (!DockerImageExists(image)) {
        BuildNaimRuntimeImage(*repo_root, image);
      }

      ensured_images.insert(image);
      return;
    }
  }

  if (ensured_images.count(image) > 0 || DockerImageExists(image)) {
    ensured_images.insert(image);
    return;
  }

  const bool loaded =
      (peer_source != nullptr &&
       peer_image_support_.LoadFromPeers(image, *peer_source, std::chrono::seconds(0))) ||
      command_support_.RunCommandOk(
          command_support_.ResolvedDockerCommand() +
          (registry_config_dir.has_value()
               ? " --config " + command_support_.ShellQuote(registry_config_dir->string())
               : std::string{}) +
          " pull " +
          command_support_.ShellQuote(image)) ||
      (peer_source != nullptr &&
       peer_image_support_.LoadFromPeers(image, *peer_source, kPeerImageWait));
  if (!loaded) {
    throw std::runtime_error(
        "required runtime image is unavailable locally, from peers and from the registry: " +
        image);
  }
  if (!DockerImageExists(image)) {
    throw std::runtime_error("required runtime image is still unavailable after pull: " + image);
  }
  ensured_images.insert(image);
}

void HostdComposeRuntimeSupport::EnsureComposeImagesAvailable(
    const naim::NodeComposePlan& compose_plan,
    ComposeMode compose_mode,
    const HostdPeerImageSupport::Source* peer_source) const {
  if (compose_mode != ComposeMode::Exec) {
    return;
  }
  std::set<std::string> images;
  for (const auto& service : compose_plan.services) {
    if (!service.image.empty()) {
      images.insert(service.image);
    }
  }
  for (const auto& image : images) {
    EnsureImageAvailable(image, peer_source);
  }
}

}  // namespace naim::hostd
