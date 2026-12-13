#pragma once

#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "app/hostd_command_support.h"
#include "app/hostd_repo_root_support.h"
#include "cli/hostd_command_line.h"
#include "naim/planning/execution_plan.h"

namespace naim::hostd {

class HostdComposeRuntimeSupport final {
 public:
  explicit HostdComposeRuntimeSupport(const HostdCommandSupport& command_support);

  static std::string EffectiveComposeSubcommand(const std::string& subcommand);
  std::string PlaneMeshNetworkName(const std::string& plane_name) const;
  void EnsureComposeMeshNetworkAvailable(
      const naim::NodeComposePlan& compose_plan,
      ComposeMode compose_mode) const;
  void PrepareModelState(
      const naim::NodeComposePlan& compose_plan,
      ComposeMode compose_mode) const;
  void RemoveComposeMeshNetworkIfUnused(
      const std::string& plane_name,
      ComposeMode compose_mode) const;
  void RunComposeCommand(
      const std::string& compose_file_path,
      const std::string& subcommand,
      ComposeMode compose_mode) const;
  void EnsureComposeImagesAvailable(
      const naim::NodeComposePlan& compose_plan,
      ComposeMode compose_mode) const;
  // Delegates the cgroup of each running skill-runner container to its
  // service user, so the runner can create the call cgroups. Run it after
  // `compose up`. A failure is logged and does not fail the apply; the
  // periodic observation tries again (HostdSkillRunnerCgroupSupervisor).
  void DelegateSkillRunnerCgroups(
      const naim::NodeComposePlan& compose_plan,
      ComposeMode compose_mode) const;
  // Runs the root-owned cgroup helper for one container. Returns the error,
  // or nothing on success.
  std::optional<std::string> DelegateSkillRunnerCgroup(const std::string& container) const;
  // Installs again the host-input guards of the model networks that a host
  // restart removed: from the stored rules, and with from_docker also for the
  // model networks of Docker that have no stored rules. Only from_docker uses
  // Docker. Returns the error, or nothing on success, without root, or when
  // the guard program is not installed.
  std::optional<std::string> RestoreModelNetworkGuards(bool from_docker) const;
  static std::string ComposeContainerName(
      const std::string& plane_name, const std::string& node_name,
      const std::string& service_name);

 private:
  static constexpr const char* kRuntimeNetworkProgram = "/usr/lib/naim/security/runtime-network.py";
  static constexpr const char* kSkillRunnerCgroupProgram =
      "/usr/lib/naim/security/skill-runner-cgroup.py";
  void RequireTrustedRuntimeProgram(const std::filesystem::path& path) const;
  std::string RuntimeNetworkCommand() const;
  std::vector<std::string> ModelBoundaryCommands(
      const NodeComposePlan& compose_plan, const std::string& operation) const;
  bool DockerImageExists(const std::string& image) const;
  bool LocalRuntimeBinaryExists(
      const std::filesystem::path& repo_root,
      const std::string& image) const;
  bool TurboQuantRuntimeBinaryExists(
      const std::filesystem::path& repo_root,
      const std::string& image) const;
  void EnsureLocalRuntimeBinary(
      const std::filesystem::path& repo_root,
      const std::string& image,
      bool force_rebuild = false) const;
  void BuildNaimRuntimeImage(
      const std::filesystem::path& repo_root,
      const std::string& image) const;
  void EnsureRuntimeImageAvailable(const std::string& image) const;

  const HostdCommandSupport& command_support_;
  HostdRepoRootSupport repo_root_support_;
};

}  // namespace naim::hostd
