#include "naim/host/app/hostd_desired_state_path_support.h"

#include "naim/runtime/model_runtime_paths.h"

#include <filesystem>

#include "naim/runtime/infer_runtime_config.h"

namespace naim::hostd {

bool HostdDesiredStatePathSupport::HasPathPrefix(
    const std::filesystem::path& path,
    const std::filesystem::path& prefix) const {
  const auto path_text = path.lexically_normal().generic_string();
  const auto prefix_text = prefix.lexically_normal().generic_string();
  return path_text == prefix_text ||
         (path_text.size() > prefix_text.size() &&
          path_text.compare(0, prefix_text.size(), prefix_text) == 0 &&
          path_text[prefix_text.size()] == '/');
}

std::string HostdDesiredStatePathSupport::RebaseManagedStorageRoot(
    const std::string& path,
    const std::string& storage_root) const {
  const std::filesystem::path original(path);
  if (!original.is_absolute()) {
    return path;
  }

  const std::filesystem::path default_root(kDefaultManagedStorageRoot);
  if (!HasPathPrefix(original, default_root)) {
    return path;
  }

  const std::filesystem::path configured_root(storage_root);
  if (configured_root.lexically_normal() == default_root.lexically_normal()) {
    return path;
  }

  return (configured_root / original.lexically_relative(default_root)).string();
}

std::string HostdDesiredStatePathSupport::RebaseManagedPath(
    const std::string& path,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::optional<std::string>& node_name) const {
  const std::string storage_rebased = RebaseManagedStorageRoot(path, storage_root);
  if (!runtime_root.has_value()) {
    return storage_rebased;
  }

  const std::filesystem::path original(storage_rebased);
  const std::filesystem::path base(*runtime_root);
  if (original.is_absolute() && base.is_absolute() && HasPathPrefix(original, base)) {
    throw std::runtime_error(
        "refusing to rebase managed path already under runtime_root: path='" +
        original.string() + "' runtime_root='" + base.string() +
        "'; check storage_root/runtime_root configuration");
  }
  const std::filesystem::path rebased =
      original.is_absolute() ? (base / original.relative_path()) : (base / original);
  if (node_name.has_value() && !node_name->empty()) {
    return (base / "nodes" / *node_name / rebased.lexically_relative(base)).string();
  }
  return rebased.string();
}

naim::DesiredState HostdDesiredStatePathSupport::RebaseStateForRuntimeRoot(
    naim::DesiredState state,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root) const {
  if (!runtime_root.has_value() &&
      storage_root == std::string(kDefaultManagedStorageRoot)) {
    return state;
  }

  for (auto& disk : state.disks) {
    disk.host_path = RebaseManagedPath(
        disk.host_path,
        storage_root,
        runtime_root,
        naim::IsNodeLocalDiskKind(disk.kind) ? std::optional<std::string>(disk.node_name)
                                              : std::nullopt);
  }
  for (auto& instance : state.instances) {
    for (auto& model_mount : instance.app_model_mounts) {
      model_mount.host_path = RebaseManagedPath(
          model_mount.host_path,
          storage_root,
          runtime_root,
          instance.node_name);
    }
  }
  return state;
}

naim::DesiredState HostdDesiredStatePathSupport::ReconcileAppliedDiskPaths(
    naim::DesiredState applied, const naim::DesiredState& desired) const {
  // Only the host that owns these mounts can establish filesystem identity.
  // Keep the shared planner independent of the Controller's filesystem.
  for (auto& disk : applied.disks) {
    for (const auto& target : desired.disks) {
      if (disk.name != target.name || disk.node_name != target.node_name ||
          disk.host_path == target.host_path) {
        continue;
      }
      std::error_code error;
      if (std::filesystem::is_directory(disk.host_path, error) && !error &&
          std::filesystem::equivalent(disk.host_path, target.host_path,
                                      error) &&
          !error) {
        disk.host_path = target.host_path;
      }
      break;
    }
  }
  return applied;
}

std::optional<std::string> HostdDesiredStatePathSupport::LiveManagedPathForRuntimePath(
    const std::string& path,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root) const {
  if (!runtime_root.has_value() || runtime_root->empty()) {
    return std::nullopt;
  }
  const std::filesystem::path runtime_base(*runtime_root);
  const std::filesystem::path runtime_path(path);
  if (!runtime_path.is_absolute() || !runtime_base.is_absolute() ||
      !HasPathPrefix(runtime_path, runtime_base)) {
    return std::nullopt;
  }

  std::filesystem::path host_path =
      std::filesystem::path("/") / runtime_path.lexically_relative(runtime_base);
  const std::filesystem::path configured_root(storage_root);
  const std::filesystem::path default_root(kDefaultManagedStorageRoot);
  if (!configured_root.is_absolute() ||
      configured_root.lexically_normal() == default_root.lexically_normal() ||
      !HasPathPrefix(configured_root, default_root) ||
      !HasPathPrefix(host_path, configured_root)) {
    return std::nullopt;
  }
  host_path = default_root / host_path.lexically_relative(configured_root);
  if (host_path.lexically_normal() == runtime_path.lexically_normal()) {
    return std::nullopt;
  }
  return host_path.string();
}

const naim::DiskSpec* HostdDesiredStatePathSupport::FindSharedDiskForNode(
    const naim::DesiredState& state,
    const std::string& node_name) const {
  for (const auto& disk : state.disks) {
    if (disk.node_name == node_name && disk.kind == naim::DiskKind::PlaneShared) {
      return &disk;
    }
  }
  return nullptr;
}

std::optional<std::string> HostdDesiredStatePathSupport::ControlFilePathForNode(
    const naim::DesiredState& state,
    const std::string& node_name,
    const std::string& file_name) const {
  const auto* shared_disk = FindSharedDiskForNode(state, node_name);
  if (shared_disk == nullptr) {
    return std::nullopt;
  }

  const std::filesystem::path control_root(state.control_root);
  const std::filesystem::path shared_container_path(shared_disk->container_path);
  std::filesystem::path relative_control_path;
  if (!state.control_root.empty() &&
      control_root.is_absolute() &&
      shared_container_path.is_absolute()) {
    const auto control_text = control_root.generic_string();
    const auto shared_text = shared_container_path.generic_string();
    if (control_text == shared_text) {
      relative_control_path = ".";
    } else if (
        control_text.size() > shared_text.size() &&
        control_text.compare(0, shared_text.size(), shared_text) == 0 &&
        control_text[shared_text.size()] == '/') {
      relative_control_path = control_root.lexically_relative(shared_container_path);
    }
  }
  if (relative_control_path.empty()) {
    relative_control_path = std::filesystem::path("control") / state.plane_name;
  }

  return (std::filesystem::path(shared_disk->host_path) / relative_control_path / file_name)
      .string();
}

std::optional<std::string> HostdDesiredStatePathSupport::InferRuntimeConfigPathForNode(
    const naim::DesiredState& state,
    const std::string& node_name) const {
  return ControlFilePathForNode(state, node_name, "infer-runtime.json");
}

std::optional<std::string> HostdDesiredStatePathSupport::DesiredStateSnapshotPathForNode(
    const naim::DesiredState& state,
    const std::string& node_name) const {
  return ControlFilePathForNode(state, node_name, "desired-state.v2.json");
}

const naim::InstanceSpec* HostdDesiredStatePathSupport::PrimaryInferInstanceForNode(
    const naim::DesiredState& state,
    const std::string& node_name) const {
  for (const auto& instance : state.instances) {
    if (instance.role == naim::InstanceRole::Infer && instance.node_name == node_name) {
      return &instance;
    }
  }
  return nullptr;
}

std::optional<std::string> HostdDesiredStatePathSupport::InferRuntimeStatusPathForInstance(
    const naim::DesiredState& state,
    const naim::InstanceSpec& infer_instance) const {
  if (infer_instance.role != naim::InstanceRole::Infer || infer_instance.name.empty()) {
    return std::nullopt;
  }
  const auto* shared = FindSharedDiskForNode(state, infer_instance.node_name);
  if (shared == nullptr) return std::nullopt;
  return (std::filesystem::path(naim::ModelRuntimePaths{}.ControlRoot(state.plane_name)) /
          naim::InferRuntimeStatusRelativePath(infer_instance.name)).string();
}

std::optional<std::string> HostdDesiredStatePathSupport::RuntimeStatusPathForNode(
    const naim::DesiredState& state,
    const std::string& node_name) const {
  if (const auto* infer = PrimaryInferInstanceForNode(state, node_name); infer != nullptr) {
    return InferRuntimeStatusPathForInstance(state, *infer);
  }
  return ControlFilePathForNode(state, node_name, "runtime-status.json");
}

std::string HostdDesiredStatePathSupport::SharedDiskHostPathForContainerPath(
    const naim::DiskSpec& shared_disk,
    const std::string& container_path,
    const std::string& fallback_relative_path) const {
  const std::filesystem::path shared_container_path(shared_disk.container_path);
  const std::filesystem::path requested_path(container_path);
  std::filesystem::path relative_path(fallback_relative_path);
  if (!container_path.empty() &&
      shared_container_path.is_absolute() &&
      requested_path.is_absolute()) {
    const auto shared_text = shared_container_path.generic_string();
    const auto requested_text = requested_path.generic_string();
    if (requested_text == shared_text) {
      relative_path = ".";
    } else if (
        requested_text.size() > shared_text.size() &&
        requested_text.compare(0, shared_text.size(), shared_text) == 0 &&
        requested_text[shared_text.size()] == '/') {
      relative_path = requested_path.lexically_relative(shared_container_path);
    }
  }
  return (std::filesystem::path(shared_disk.host_path) / relative_path).string();
}

}  // namespace naim::hostd
