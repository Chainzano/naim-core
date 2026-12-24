#include "naim/host/app/hostd_local_state_repository.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/core/atomic_file.h"
#include "naim/state/state_json.h"
#include "naim/state/state_json_document.h"

namespace naim::hostd {
namespace {

constexpr char kGeneration[] = "hostd_applied_generation";

// Only older installations need a summary as the sole source of node state.
// A late summary write must never restore a plane after its removal.
std::filesystem::path PlaneRecordsMarker(
    const std::string& state_root,
    const std::string& node_name) {
  return std::filesystem::path(state_root) / node_name / "plane-records-only";
}

void WriteSnapshot(const std::string& path,
                   const naim::DesiredState& state,
                   std::optional<int> generation) {
  if (generation && *generation < 0) {
    throw std::invalid_argument("applied generation must be nonnegative");
  }
  auto document = naim::DesiredStateDocument(state);
  document[kGeneration] = generation ? nlohmann::json(*generation) : nlohmann::json(nullptr);
  WriteLocalFileAtomically(path, document.dump(2) + "\n");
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
    return LoadPlaneSnapshot(state_root, node_name, *plane_name).generation;
  }
  return LoadNodeSnapshot(state_root, node_name).generation;
}

HostdLocalStateRepository::AppliedSnapshot HostdLocalStateRepository::LoadPlaneSnapshot(
    const std::string& state_root,
    const std::string& node_name,
    const std::string& plane_name) const {
  return ReadSnapshot(state_root, node_name, plane_name, true);
}

HostdLocalStateRepository::AppliedSnapshot HostdLocalStateRepository::ReadSnapshot(
    const std::string& state_root,
    const std::string& node_name,
    const std::optional<std::string>& plane_name,
    bool strict_generation) const {
  const auto path = plane_name
      ? path_support_.LocalPlaneStatePath(state_root, node_name, *plane_name)
      : path_support_.LocalStatePath(state_root, node_name);
  if (!std::filesystem::exists(path)) {
    return {};
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    throw std::runtime_error("failed to open local state file: " + path);
  }
  const auto document = nlohmann::json::parse(input);
  AppliedSnapshot snapshot{naim::ReadDesiredStateDocument(document), std::nullopt};
  try {
    const auto field = document.find(kGeneration);
    if (field == document.end()) {
      // Only records written before the first snapshot use the separate generation file.
      snapshot.generation = LoadGenerationFromPath(plane_name
          ? path_support_.LocalPlaneGenerationPath(state_root, node_name, *plane_name)
          : path_support_.LocalGenerationPath(state_root, node_name));
    } else if (!field->is_null()) {
      if (!field->is_number_integer() || *field < 0 ||
          *field > std::numeric_limits<int>::max()) {
        throw std::runtime_error("invalid applied generation: " + path);
      }
      snapshot.generation = field->get<int>();
    }
  } catch (const std::runtime_error&) {
    if (strict_generation) {
      throw;
    }
    std::cerr << "hostd warning: cannot load applied generation for " << path << "\n";
  }
  return snapshot;
}

HostdLocalStateRepository::PlaneRecords HostdLocalStateRepository::ReadPlaneRecords(
    const std::string& state_root,
    const std::string& node_name) const {
  PlaneRecords records;
  for (const auto& plane : path_support_.ListLocalPlaneNames(state_root, node_name)) {
    try {
      auto [state, generation] = ReadSnapshot(state_root, node_name, plane, false);
      if (state) {
        records.states.push_back(std::move(*state));
        if (generation && (!records.generation || *generation > *records.generation)) {
          records.generation = generation;
        }
      }
    } catch (const std::exception&) {
      records.unreadable = true;
      std::cerr << "hostd warning: cannot load applied plane state " << plane << "\n";
    }
  }
  return records;
}

HostdLocalStateRepository::AppliedSnapshot HostdLocalStateRepository::LoadNodeSnapshot(
    const std::string& state_root,
    const std::string& node_name) const {
  const auto records = ReadPlaneRecords(state_root, node_name);
  if (!records.states.empty()) {
    return {MergeLocalAppliedStates(records.states), records.generation};
  }
  // An older aggregate may contain stale copies of unreadable planes.
  if (records.unreadable || std::filesystem::exists(PlaneRecordsMarker(state_root, node_name))) {
    return {};
  }
  return ReadSnapshot(state_root, node_name, std::nullopt, false);
}

std::vector<naim::DesiredState> HostdLocalStateRepository::LoadAllLocalAppliedStates(
    const std::string& state_root,
    const std::string& node_name) const {
  auto records = ReadPlaneRecords(state_root, node_name);
  if (records.states.empty() && !records.unreadable &&
      !std::filesystem::exists(PlaneRecordsMarker(state_root, node_name))) {
    auto state = LoadStateFromPath(path_support_.LocalStatePath(state_root, node_name));
    if (state) {
      records.states.push_back(std::move(*state));
    }
  }
  return std::move(records.states);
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
  const auto records = ReadPlaneRecords(state_root, node_name);
  if (!records.states.empty()) {
    WriteSnapshot(path_support_.LocalStatePath(state_root, node_name),
                  MergeLocalAppliedStates(records.states), records.generation);
  } else if (!records.unreadable) {
    RemoveStateFileIfExists(path_support_.LocalStatePath(state_root, node_name));
  }
}

void HostdLocalStateRepository::SaveLocalAppliedState(
    const std::string& state_root,
    const std::string& node_name,
    const naim::DesiredState& state,
    const std::string& plane_name,
    std::optional<int> generation) const {
  WriteSnapshot(path_support_.LocalPlaneStatePath(state_root, node_name, plane_name),
                state, generation);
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
  // An empty directory can belong to a failed first write on an older node.
  const auto plane_path = path_support_.LocalPlaneStatePath(state_root, node_name, plane_name);
  if (std::filesystem::exists(std::filesystem::symlink_status(plane_path))) {
    // Refresh on each removal, including a retry after a failed directory sync.
    WriteLocalFileAtomically(PlaneRecordsMarker(state_root, node_name), "1\n");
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
  if (!(input >> generation) || generation < 0) {
    throw std::runtime_error("invalid generation number: " + path);
  }
  if (!input.eof()) {
    input >> std::ws;
  }
  if (!input.eof() || input.bad()) {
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

}  // namespace naim::hostd
