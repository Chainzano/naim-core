#include "naim/host/app/hostd_local_state_repository.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#if defined(_WIN32)
#include <io.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

#include "naim/core/platform_compat.h"
#include "naim/state/state_json.h"

namespace naim::hostd {

namespace {

void WriteLocalFileAtomically(const std::filesystem::path& path, const std::string& contents) {
  const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
  std::filesystem::create_directories(parent);

  static std::atomic<unsigned long long> sequence{0};
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto process = naim::platform::CurrentProcessId();
  auto temporary = path;
  temporary += ".tmp-" + std::to_string(process) + "-" + std::to_string(now) + "-" +
               std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
#if defined(_WIN32)
  const int descriptor = ::_wopen(temporary.c_str(),
                                 _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY | _O_NOINHERIT,
                                 _S_IREAD | _S_IWRITE);
#else
  const int descriptor = ::open(temporary.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
#endif
  if (descriptor < 0) {
    throw std::runtime_error("failed to create a temporary local state file for " + path.string());
  }

  try {
#if defined(_WIN32)
    std::FILE* stream = ::_fdopen(descriptor, "wb");
#else
    std::FILE* stream = ::fdopen(descriptor, "wb");
#endif
    if (stream == nullptr) {
#if defined(_WIN32)
      ::_close(descriptor);
#else
      ::close(descriptor);
#endif
      throw std::runtime_error("failed to open a temporary local state file for " + path.string());
    }
    std::unique_ptr<std::FILE, decltype(&std::fclose)> output(stream, std::fclose);
    if (std::fwrite(contents.data(), 1, contents.size(), output.get()) != contents.size() ||
        std::fflush(output.get()) != 0) {
      throw std::runtime_error("failed to write the local state file " + path.string());
    }
#if defined(_WIN32)
    const int sync_result = ::_commit(descriptor);
#else
    const int sync_result = ::fsync(descriptor);
#endif
    if (sync_result != 0 || std::fclose(output.release()) != 0) {
      throw std::runtime_error("failed to sync the local state file " + path.string());
    }
    std::filesystem::rename(temporary, path);
#if !defined(_WIN32)
    const int directory = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
      throw std::runtime_error("failed to open the local state directory " + parent.string());
    }
    const int directory_sync_result = ::fsync(directory);
    ::close(directory);
    if (directory_sync_result != 0) {
      throw std::runtime_error("failed to sync the local state directory " + parent.string());
    }
#endif
  } catch (...) {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    throw;
  }
}

}  // namespace

HostdLocalStateRepository::HostdLocalStateRepository(
    const HostdLocalStatePathSupport& path_support)
    : path_support_(path_support) {}

std::optional<int> HostdLocalStateRepository::LoadLocalAppliedGeneration(
    const std::string& state_root,
    const std::string& node_name,
    const std::optional<std::string>& plane_name) const {
  if (plane_name.has_value()) {
    return LoadGenerationFromPath(
        path_support_.LocalPlaneGenerationPath(state_root, node_name, *plane_name));
  }
  const std::string aggregate_path = path_support_.LocalGenerationPath(state_root, node_name);
  if (std::filesystem::exists(aggregate_path)) {
    return LoadGenerationFromPath(aggregate_path);
  }
  std::optional<int> generation;
  for (const auto& current_plane_name : path_support_.ListLocalPlaneNames(state_root, node_name)) {
    const auto plane_generation = LoadGenerationFromPath(
        path_support_.LocalPlaneGenerationPath(state_root, node_name, current_plane_name));
    if (!plane_generation.has_value()) {
      continue;
    }
    generation = generation.has_value() ? std::max(*generation, *plane_generation)
                                        : *plane_generation;
  }
  return generation;
}

void HostdLocalStateRepository::SaveLocalAppliedGeneration(
    const std::string& state_root,
    const std::string& node_name,
    int generation,
    const std::optional<std::string>& plane_name) const {
  const std::string path = plane_name.has_value()
                               ? path_support_.LocalPlaneGenerationPath(
                                     state_root,
                                     node_name,
                                     *plane_name)
                               : path_support_.LocalGenerationPath(state_root, node_name);
  WriteLocalFileAtomically(path, std::to_string(generation) + "\n");
}

std::vector<naim::DesiredState> HostdLocalStateRepository::LoadAllLocalAppliedStates(
    const std::string& state_root,
    const std::string& node_name) const {
  bool has_unreadable_state = false;
  auto result = LoadLocalPlaneStates(state_root, node_name, has_unreadable_state);
  // The aggregate can contain stale copies of the unreadable plane states.
  if (!result.empty() || has_unreadable_state) {
    return result;
  }
  const auto aggregate_state =
      LoadStateFromPath(path_support_.LocalStatePath(state_root, node_name));
  if (aggregate_state.has_value()) {
    result.push_back(*aggregate_state);
  }
  return result;
}

std::vector<naim::DesiredState> HostdLocalStateRepository::LoadLocalPlaneStates(
    const std::string& state_root,
    const std::string& node_name,
    bool& has_unreadable_state) const {
  std::vector<naim::DesiredState> states;
  for (const auto& plane_name : path_support_.ListLocalPlaneNames(state_root, node_name)) {
    const auto path = path_support_.LocalPlaneStatePath(state_root, node_name, plane_name);
    try {
      auto state = LoadStateFromPath(path);
      if (state.has_value()) {
        states.push_back(std::move(*state));
      }
    } catch (const std::exception&) {
      has_unreadable_state = true;
      std::cerr << "hostd warning: cannot load applied plane state " << path << "\n";
    }
  }
  return states;
}

std::optional<naim::DesiredState> HostdLocalStateRepository::LoadLocalAppliedState(
    const std::string& state_root,
    const std::string& node_name,
    const std::optional<std::string>& plane_name) const {
  if (plane_name.has_value()) {
    return LoadStateFromPath(
        path_support_.LocalPlaneStatePath(state_root, node_name, *plane_name));
  }
  const auto states = LoadAllLocalAppliedStates(state_root, node_name);
  if (states.empty()) {
    return std::nullopt;
  }
  return MergeLocalAppliedStates(states);
}

void HostdLocalStateRepository::RewriteAggregateLocalState(
    const std::string& state_root,
    const std::string& node_name) const {
  bool has_unreadable_state = false;
  const auto states = LoadLocalPlaneStates(state_root, node_name, has_unreadable_state);
  if (states.empty()) {
    if (!has_unreadable_state) {
      RemoveStateFileIfExists(path_support_.LocalStatePath(state_root, node_name));
    }
    return;
  }
  WriteLocalStateFile(
      MergeLocalAppliedStates(states),
      path_support_.LocalStatePath(state_root, node_name));
}

void HostdLocalStateRepository::RewriteAggregateLocalGeneration(
    const std::string& state_root,
    const std::string& node_name) const {
  std::optional<int> generation;
  for (const auto& plane_name : path_support_.ListLocalPlaneNames(state_root, node_name)) {
    const auto plane_generation = LoadGenerationFromPath(
        path_support_.LocalPlaneGenerationPath(state_root, node_name, plane_name));
    if (!plane_generation.has_value()) {
      continue;
    }
    generation = generation.has_value() ? std::max(*generation, *plane_generation)
                                        : *plane_generation;
  }
  if (generation.has_value()) {
    SaveLocalAppliedGeneration(state_root, node_name, *generation, std::nullopt);
  } else {
    RemoveStateFileIfExists(path_support_.LocalGenerationPath(state_root, node_name));
  }
}

void HostdLocalStateRepository::SaveLocalAppliedState(
    const std::string& state_root,
    const std::string& node_name,
    const naim::DesiredState& state,
    const std::optional<std::string>& plane_name) const {
  const std::string effective_plane_name =
      plane_name.has_value() ? *plane_name : state.plane_name;
  const std::string path =
      plane_name.has_value()
          ? path_support_.LocalPlaneStatePath(state_root, node_name, effective_plane_name)
          : path_support_.LocalStatePath(state_root, node_name);
  WriteLocalStateFile(state, path);
}

void HostdLocalStateRepository::RemoveLocalAppliedPlaneState(
    const std::string& state_root,
    const std::string& node_name,
    const std::string& plane_name) const {
  const std::filesystem::path plane_root(
      path_support_.LocalPlaneRoot(state_root, node_name, plane_name));
  if (!std::filesystem::exists(plane_root)) {
    return;
  }
  std::error_code error;
  std::filesystem::remove_all(plane_root, error);
  if (error) {
    throw std::runtime_error(
        "failed to remove plane state root for plane '" + plane_name + "': " + error.message());
  }
}

void HostdLocalStateRepository::PrintLocalStateSummary(
    const naim::DesiredState& state,
    const std::string& state_path,
    const std::string& node_name,
    const std::optional<int>& generation) const {
  std::cout << "hostd local state for node=" << node_name << "\n";
  std::cout << "state_path=" << state_path << "\n";
  if (generation.has_value()) {
    std::cout << "applied_generation=" << *generation << "\n";
  }
  std::cout << "plane=" << state.plane_name << "\n";
  std::cout << "disks=" << state.disks.size() << "\n";
  std::cout << "instances=" << state.instances.size() << "\n";
  for (const auto& disk : state.disks) {
    std::cout << "  - disk=" << disk.name
              << " kind=" << naim::ToString(disk.kind)
              << " host_path=" << disk.host_path
              << " realized=directory-backed"
              << " exists=" << (std::filesystem::exists(disk.host_path) ? "yes" : "no")
              << "\n";
  }
  for (const auto& instance : state.instances) {
    std::cout << "  - " << instance.name << " role=" << naim::ToString(instance.role)
              << " image=" << instance.image << "\n";
  }
}

std::string HostdLocalStateRepository::RequireSingleNodeName(
    const naim::DesiredState& state) const {
  if (state.nodes.empty()) {
    throw std::runtime_error("desired node state is empty");
  }
  const std::string node_name = state.nodes.front().name;
  if (node_name.empty()) {
    throw std::runtime_error("desired node state has an empty node name");
  }
  for (const auto& node : state.nodes) {
    if (node.name != node_name) {
      throw std::runtime_error(
          "desired node state contains multiple node entries; expected a node-sliced state");
    }
  }
  for (const auto& disk : state.disks) {
    if (!disk.node_name.empty() && disk.node_name != node_name) {
      throw std::runtime_error(
          "desired node state contains disk '" + disk.name + "' for node '" + disk.node_name +
          "' while applying node '" + node_name + "'");
    }
  }
  for (const auto& instance : state.instances) {
    if (!instance.node_name.empty() && instance.node_name != node_name) {
      throw std::runtime_error(
          "desired node state contains instance '" + instance.name + "' for node '" +
          instance.node_name + "' while applying node '" + node_name + "'");
    }
  }
  return node_name;
}

std::optional<int> HostdLocalStateRepository::LoadGenerationFromPath(
    const std::string& path) const {
  if (!std::filesystem::exists(path)) {
    return std::nullopt;
  }
  std::ifstream input(path);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open generation file: " + path);
  }
  int generation = 0;
  input >> generation;
  if (!input.good() && !input.eof()) {
    throw std::runtime_error("failed to parse generation file: " + path);
  }
  return generation;
}

std::optional<naim::DesiredState> HostdLocalStateRepository::LoadStateFromPath(
    const std::string& path) const {
  if (!std::filesystem::exists(path)) {
    return std::nullopt;
  }
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open local state file: " + path);
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  if (!input.good() && !input.eof()) {
    throw std::runtime_error("failed to read local state file: " + path);
  }
  return naim::DeserializeDesiredStateJson(buffer.str());
}

naim::DesiredState HostdLocalStateRepository::MergeLocalAppliedStates(
    const std::vector<naim::DesiredState>& states) const {
  if (states.empty()) {
    throw std::runtime_error("cannot merge empty local state list");
  }

  naim::DesiredState merged = states.front();
  if (states.size() > 1) {
    merged.plane_name.clear();
    merged.plane_shared_disk_name.clear();
  }
  merged.runtime_gpu_nodes.clear();
  merged.nodes.clear();
  merged.disks.clear();
  merged.instances.clear();

  std::set<std::string> seen_nodes;
  std::set<std::string> seen_runtime_gpu_nodes;
  for (const auto& state : states) {
    for (const auto& node : state.nodes) {
      if (seen_nodes.insert(node.name).second) {
        merged.nodes.push_back(node);
      }
    }
    for (const auto& runtime_gpu_node : state.runtime_gpu_nodes) {
      const std::string key = runtime_gpu_node.node_name + ":" + runtime_gpu_node.gpu_device;
      if (seen_runtime_gpu_nodes.insert(key).second) {
        merged.runtime_gpu_nodes.push_back(runtime_gpu_node);
      }
    }
    merged.disks.insert(merged.disks.end(), state.disks.begin(), state.disks.end());
    merged.instances.insert(merged.instances.end(), state.instances.begin(), state.instances.end());
  }
  return merged;
}

void HostdLocalStateRepository::RemoveStateFileIfExists(const std::string& path) const {
  std::error_code error;
  std::filesystem::remove(path, error);
  if (error) {
    throw std::runtime_error("failed to remove state file: " + path + ": " + error.message());
  }
}

void HostdLocalStateRepository::WriteLocalStateFile(
    const naim::DesiredState& state,
    const std::string& path) const {
  WriteLocalFileAtomically(path, naim::SerializeDesiredStateJson(state) + "\n");
}

}  // namespace naim::hostd
