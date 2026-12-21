#include "naim/planning/network_snapshot.h"

namespace naim {

namespace {

using nlohmann::json;

// Parses an availability string from the wire; anything unrecognized is
// kUnknown (never an exception).
NodeSelectionAvailability ParseAvailability(const std::string& value) {
  if (value == "available") {
    return NodeSelectionAvailability::kAvailable;
  }
  if (value == "draining") {
    return NodeSelectionAvailability::kDraining;
  }
  if (value == "unavailable") {
    return NodeSelectionAvailability::kUnavailable;
  }
  if (value == "overloaded") {
    return NodeSelectionAvailability::kOverloaded;
  }
  return NodeSelectionAvailability::kUnknown;
}

json SerializeNodeState(const NodeState& state) {
  return json{
      {"node_name", state.load.node_name},
      {"cpu", state.load.cpu},
      {"gpu", state.load.gpu},
      {"disk", state.load.disk},
      {"min", state.load.min},
      {"max", state.load.max},
      {"observed_at_ms", state.load.observed_at_ms},
      {"stale", state.load.stale},
      {"availability", NodeSelectionAvailabilityToString(state.availability)},
      {"controller_name", state.controller_name},
      {"gpu_count", state.gpu_count},
      {"direct_connections", state.direct_connections},
      {"machine_count", state.machine_count},
      {"idle_machine_count", state.idle_machine_count},
  };
}

// Folds a flat state list into the snapshot's node map: empty node names
// are ignored, duplicates resolve first-occurrence-wins.
void FoldStates(const std::vector<NodeState>& states,
                std::map<std::string, NodeState>* nodes) {
  for (const auto& state : states) {
    if (state.load.node_name.empty()) {
      continue;
    }
    nodes->try_emplace(state.load.node_name, state);
  }
}

}  // namespace

std::vector<NodeState> NetworkSnapshot::AsNodeStates() const {
  std::vector<NodeState> states;
  states.reserve(nodes.size());
  for (const auto& [name, state] : nodes) {
    states.push_back(state);
  }
  return states;
}

bool operator==(const NetworkSnapshot& a, const NetworkSnapshot& b) {
  if (a.captured_at_ms != b.captured_at_ms ||
      a.controller_name != b.controller_name || a.nodes.size() != b.nodes.size()) {
    return false;
  }
  for (const auto& [name, state] : a.nodes) {
    const auto it = b.nodes.find(name);
    if (it == b.nodes.end()) {
      return false;
    }
    const NodeState& other = it->second;
    if (state.load.node_name != other.load.node_name ||
        state.load.cpu != other.load.cpu || state.load.gpu != other.load.gpu ||
        state.load.disk != other.load.disk ||
        state.load.min != other.load.min || state.load.max != other.load.max ||
        state.load.observed_at_ms != other.load.observed_at_ms ||
        state.load.stale != other.load.stale ||
        state.availability != other.availability ||
        state.controller_name != other.controller_name ||
        state.gpu_count != other.gpu_count ||
        state.direct_connections != other.direct_connections ||
        state.machine_count != other.machine_count ||
        state.idle_machine_count != other.idle_machine_count) {
      return false;
    }
  }
  return true;
}

NetworkSnapshot CollectNetworkSnapshot(
    const INetworkSnapshotSource& source, const std::string& controller_name,
    std::int64_t now_ms) {
  NetworkSnapshot snapshot;
  snapshot.captured_at_ms = now_ms;
  snapshot.controller_name = controller_name;
  FoldStates(source.CurrentNodeStates(now_ms), &snapshot.nodes);
  return snapshot;
}

NetworkSnapshot CaptureNetworkSnapshot(
    const INetworkSnapshotSource& source, INetworkSnapshotStore& store,
    const std::string& controller_name, std::int64_t now_ms) {
  NetworkSnapshot snapshot =
      CollectNetworkSnapshot(source, controller_name, now_ms);
  store.Save(snapshot);
  return snapshot;
}

nlohmann::json SerializeNetworkSnapshot(const NetworkSnapshot& snapshot) {
  json nodes = json::array();
  for (const auto& [name, state] : snapshot.nodes) {
    nodes.push_back(SerializeNodeState(state));
  }
  return json{
      {"contract_version", kNetworkSnapshotContractVersion},
      {"captured_at_ms", snapshot.captured_at_ms},
      {"controller_name", snapshot.controller_name},
      {"nodes", std::move(nodes)},
  };
}

// Reads an optional load field: absent -> 0, non-number -> nullopt (the
// caller rejects the whole payload).
static std::optional<double> ReadLoadField(const json& node, const char* field) {
  if (!node.contains(field)) {
    return 0.0;
  }
  if (!node[field].is_number()) {
    return std::nullopt;
  }
  return node[field].get<double>();
}

std::optional<NetworkSnapshot> ParseNetworkSnapshot(const nlohmann::json& value) {
  if (!value.is_object()) {
    return std::nullopt;
  }

  // Contract version: absent = current (additive compatibility); present
  // but different = reject the whole payload.
  if (value.contains("contract_version")) {
    const auto& version = value["contract_version"];
    if (!version.is_number_integer() ||
        version.get<int>() != kNetworkSnapshotContractVersion) {
      return std::nullopt;
    }
  }
  if (!value.contains("captured_at_ms") ||
      !value["captured_at_ms"].is_number_integer() ||
      value["captured_at_ms"].get<std::int64_t>() < 0) {
    return std::nullopt;
  }
  if (!value.contains("controller_name") || !value["controller_name"].is_string()) {
    return std::nullopt;
  }
  if (value.contains("nodes") && !value["nodes"].is_array()) {
    return std::nullopt;
  }

  NetworkSnapshot snapshot;
  snapshot.captured_at_ms = value["captured_at_ms"].get<std::int64_t>();
  snapshot.controller_name = value["controller_name"].get<std::string>();

  if (value.contains("nodes")) {
    for (const auto& node : value["nodes"]) {
      if (!node.is_object() || !node.contains("node_name") ||
          !node["node_name"].is_string() ||
          node["node_name"].get<std::string>().empty()) {
        return std::nullopt;
      }

      NodeState state;
      state.load.node_name = node["node_name"].get<std::string>();
      const auto cpu = ReadLoadField(node, "cpu");
      const auto gpu = ReadLoadField(node, "gpu");
      const auto disk = ReadLoadField(node, "disk");
      const auto min_load = ReadLoadField(node, "min");
      const auto max_load = ReadLoadField(node, "max");
      if (!cpu.has_value() || !gpu.has_value() || !disk.has_value() ||
          !min_load.has_value() || !max_load.has_value()) {
        return std::nullopt;
      }
      state.load.cpu = *cpu;
      state.load.gpu = *gpu;
      state.load.disk = *disk;
      state.load.min = *min_load;
      state.load.max = *max_load;

      if (node.contains("observed_at_ms") &&
          !node["observed_at_ms"].is_number_integer()) {
        return std::nullopt;
      }
      state.load.observed_at_ms = node.value("observed_at_ms", std::int64_t{0});
      if (node.contains("stale") && !node["stale"].is_boolean()) {
        return std::nullopt;
      }
      state.load.stale = node.value("stale", false);

      std::string availability_text = "unknown";
      if (node.contains("availability")) {
        if (!node["availability"].is_string()) {
          return std::nullopt;
        }
        availability_text = node["availability"].get<std::string>();
      }
      state.availability = ParseAvailability(availability_text);

      if (node.contains("controller_name") &&
          !node["controller_name"].is_string()) {
        return std::nullopt;
      }
      state.controller_name = node.value("controller_name", std::string{});

      // Additive: absent in older payloads -> 0.
      if (node.contains("gpu_count") && !node["gpu_count"].is_number_integer()) {
        return std::nullopt;
      }
      state.gpu_count = node.value("gpu_count", 0);
      if (node.contains("direct_connections") &&
          !node["direct_connections"].is_number_integer()) {
        return std::nullopt;
      }
      state.direct_connections = node.value("direct_connections", 0);
      // Additive: absent in older payloads -> -1 (machine capacity unknown).
      if (node.contains("machine_count") &&
          !node["machine_count"].is_number_integer()) {
        return std::nullopt;
      }
      state.machine_count = node.value("machine_count", -1);
      if (node.contains("idle_machine_count") &&
          !node["idle_machine_count"].is_number_integer()) {
        return std::nullopt;
      }
      state.idle_machine_count = node.value("idle_machine_count", -1);

      // Duplicate node names: first occurrence wins.
      snapshot.nodes.try_emplace(state.load.node_name, std::move(state));
    }
  }

  return snapshot;
}

}  // namespace naim