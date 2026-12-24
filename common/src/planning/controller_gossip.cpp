#include "naim/planning/controller_gossip.h"

#include <algorithm>
#include <cmath>
#include <string>

#include "naim/planning/node_freshness.h"
#include "naim/planning/node_selection_config.h"

namespace naim {
namespace {

constexpr std::size_t kMaxNodeNameLength = 128;
constexpr std::size_t kMaxGossipedControllers = 1024;
constexpr std::size_t kMaxControllerUrlLength = 512;

// Sanitize one untrusted load dimension: non-finite -> 0, then clamp to
// [0,1]. Gossiped load is untrusted data; the wire must stay strict JSON and
// a crafted value can never escape the unit range.
double SanitizeLoadDimension(double value) {
  if (!std::isfinite(value)) {
    return 0.0;
  }
  return std::clamp(value, 0.0, 1.0);
}

// Re-derive the {min,max} aggregate from the (already sanitized) three
// dimensions so a peer cannot advertise an inconsistent min/max.
void DeriveMinMax(NodeLoadSnapshot& snapshot) {
  snapshot.min = std::min({snapshot.cpu, snapshot.gpu, snapshot.disk});
  snapshot.max = std::max({snapshot.cpu, snapshot.gpu, snapshot.disk});
}

// Trim ASCII whitespace (spaces, tabs, CR, LF) from both ends of a string.
std::string Trim(const std::string& s) {
  static const char* kWhitespace = " \t\r\n";
  const auto begin = s.find_first_not_of(kWhitespace);
  if (begin == std::string::npos) {
    return std::string{};
  }
  const auto end = s.find_last_not_of(kWhitespace);
  return s.substr(begin, end - begin + 1);
}

// A deterministic total order over the remaining fields: the FINAL tie-break
// when version and observed_at_ms are equal, so the winner never depends on
// the argument position (the merge stays commutative even for identical
// version+timestamp conflicts).
bool StateLess(const GossipControllerState& a,
               const GossipControllerState& b) {
  if (a.controller_url != b.controller_url)
    return a.controller_url < b.controller_url;
  if (a.load.cpu != b.load.cpu)
    return a.load.cpu < b.load.cpu;
  if (a.load.gpu != b.load.gpu)
    return a.load.gpu < b.load.gpu;
  if (a.load.disk != b.load.disk)
    return a.load.disk < b.load.disk;
  if (a.load.min != b.load.min)
    return a.load.min < b.load.min;
  if (a.load.max != b.load.max)
    return a.load.max < b.load.max;
  if (a.platform != b.platform)
    return a.platform < b.platform;
  if (a.model != b.model)
    return a.model < b.model;
  if (a.memory_bytes != b.memory_bytes)
    return a.memory_bytes < b.memory_bytes;
  if (a.gpu_count != b.gpu_count)
    return a.gpu_count < b.gpu_count;
  if (a.direct_connections != b.direct_connections)
    return a.direct_connections < b.direct_connections;
  if (a.machine_count != b.machine_count)
    return a.machine_count < b.machine_count;
  return a.idle_machine_count < b.idle_machine_count;
}

// The winner of two gossiped states for the SAME node name: the higher
// version, breaking ties by the newer self-report (observed_at_ms), and
// finally by the deterministic field order above. Returns true when
// `candidate` beats `current`. Because this is a total order independent of
// argument position, MergeGossipView is commutative.
bool Beats(const GossipControllerState& candidate,
           const GossipControllerState& current) {
  if (candidate.version != current.version) {
    return candidate.version > current.version;
  }
  if (candidate.load.observed_at_ms != current.load.observed_at_ms) {
    return candidate.load.observed_at_ms > current.load.observed_at_ms;
  }
  return StateLess(current, candidate);
}

}  // namespace

GossipMergeResult MergeGossipView(const GossipView& mine,
                                  const GossipView& theirs) {
  GossipMergeResult result;
  result.view = mine;
  for (const auto& [name, entry] : result.view) {
    result.max_version = std::max(result.max_version, entry.version);
  }
  for (const auto& [name, entry] : theirs) {
    result.max_version = std::max(result.max_version, entry.version);
    const auto it = result.view.find(name);
    if (it == result.view.end()) {
      result.view.emplace(name, entry);
    } else if (Beats(entry, it->second)) {
      it->second = entry;
    }
  }
  return result;
}

// How many controllers in `view` the controller named `self_name` can reach
// directly: the count of OTHER entries with a non-empty controller_url.
int CountDirectConnections(const GossipView& view, const std::string& self_name) {
  int count = 0;
  for (const auto& [name, entry] : view) {
    if (name == self_name) {
      continue;
    }
    if (!entry.controller_url.empty()) {
      ++count;
    }
  }
  return count;
}

std::vector<NodeState> GossipViewToNodeStates(const GossipView& view,
                                              const NodeState& self,
                                              std::int64_t now_ms,
                                              std::int64_t max_age_ms,
                                              double overload_threshold) {
  const NodeFreshnessPolicy freshness{max_age_ms};
  std::vector<NodeState> states;

  // The local controller's own identity (its self-state load.node_name): the
  // matching gossiped entry is an echo of self and is overridden by the
  // fresher local state above.
  const std::string self_name = self.load.node_name;
  NodeState self_state = self;
  // The self's topology/capability come from its own gossiped self-report
  // (the same values every peer sees), so all controllers show the self
  // identically (a fresh local view size would desync it from the peers).
  const auto self_it = view.find(self_name);
  if (self_it != view.end()) {
    self_state.gpu_count = self_it->second.gpu_count;
    self_state.direct_connections = self_it->second.direct_connections;
    self_state.machine_count = self_it->second.machine_count;
    self_state.idle_machine_count = self_it->second.idle_machine_count;
    self_state.platform = self_it->second.platform;
    self_state.model = self_it->second.model;
    self_state.memory_bytes = self_it->second.memory_bytes;
  } else {
    self_state.direct_connections = CountDirectConnections(view, self_name);
  }
  states.push_back(std::move(self_state));
  for (const auto& [name, entry] : view) {
    if (name.empty() || name == self_name) {
      continue;
    }
    NodeState state;
    state.controller_name = name;
    state.gpu_count = entry.gpu_count;
    state.direct_connections = entry.direct_connections;
    state.machine_count = entry.machine_count;
    state.idle_machine_count = entry.idle_machine_count;
    state.platform = entry.platform;
    state.model = entry.model;
    state.memory_bytes = entry.memory_bytes;
    if (entry.load.observed_at_ms > 0) {
      // A classifiable gossiped self-report: carry its load, classify its
      // freshness at now_ms, and derive availability from the dominant load
      // (the same rule self and local peers use). A stale report still
      // carries its load (the selector excludes it via the stale reason).
      state.load = entry.load;
      state.load.node_name = name;
      state.load.stale = ClassifySnapshot(entry.load.observed_at_ms, now_ms,
                                          freshness) !=
                         NodeSnapshotState::kFresh;
      state.availability =
          IsNodeOverloaded(state.load, overload_threshold)
              ? NodeSelectionAvailability::kOverloaded
              : NodeSelectionAvailability::kAvailable;
    } else {
      // No classifiable self-report (observed_at_ms <= 0): a zero, stale
      // placeholder with unknown availability — never treated as "free".
      state.load.node_name = name;
      state.load.observed_at_ms = 0;
      state.load.stale = true;
      state.availability = NodeSelectionAvailability::kUnknown;
    }
    states.push_back(std::move(state));
  }
  return states;
}
nlohmann::json SerializeGossipView(const GossipView& view) {
  // Total on its input: non-finite load dimensions are sanitized to 0 before
  // encoding so the wire stays strict JSON.
  nlohmann::json controllers = nlohmann::json::array();
  for (const auto& [name, entry] : view) {
    NodeLoadSnapshot load = entry.load;
    load.node_name = name;
    load.cpu = SanitizeLoadDimension(load.cpu);
    load.gpu = SanitizeLoadDimension(load.gpu);
    load.disk = SanitizeLoadDimension(load.disk);
    DeriveMinMax(load);
    controllers.push_back({
        {"node_name", entry.node_name},
        {"controller_url", entry.controller_url},
        {"version", entry.version},
        {"gpu_count", entry.gpu_count},
        {"direct_connections", entry.direct_connections},
        {"machine_count", entry.machine_count},
        {"idle_machine_count", entry.idle_machine_count},
        {"platform", entry.platform},
        {"model", entry.model},
        {"memory_bytes", entry.memory_bytes},
        {
            "load",
            {
                {"node_name", load.node_name},
                {"cpu", load.cpu},
                {"gpu", load.gpu},
                {"disk", load.disk},
                {"min", load.min},
                {"max", load.max},
                {"observed_at_ms", load.observed_at_ms},
            },
        },
    });
  }
  return {
      {"protocol_version", kControllerGossipProtocolVersion},
      {"controllers", controllers},
  };
}

std::optional<GossipView> ParseGossipView(const nlohmann::json& input) {
  // Structural codec, total on its input: malformed or non-object input
  // yields nullopt, never an exception. Bounded. Gossiped load is untrusted:
  // each load is re-sanitized (finite, clamped to [0,1]) and min/max is
  // re-derived, and entries with an empty/oversized node_name are dropped,
  // so a buggy or malicious peer can never crash a consumer or poison the
  // view.
  try {
    if (!input.is_object()) {
      return std::nullopt;
    }
    if (!input.contains("protocol_version") ||
        !input.at("protocol_version").is_number_integer()) {
      return std::nullopt;
    }
    if (input.at("protocol_version").get<int>() !=
        kControllerGossipProtocolVersion) {
      return std::nullopt;
    }
    if (!input.contains("controllers") || !input.at("controllers").is_array()) {
      return std::nullopt;
    }
    const auto& controllers = input.at("controllers");
    if (controllers.size() > kMaxGossipedControllers) {
      return std::nullopt;
    }

    GossipView view;
    for (const auto& raw : controllers) {
      if (!raw.is_object()) {
        return std::nullopt;
      }
      for (const char* field : {"node_name", "controller_url", "version",
                                "load"}) {
        if (!raw.contains(field)) {
          return std::nullopt;
        }
      }
      if (!raw.at("node_name").is_string() ||
          !raw.at("controller_url").is_string()) {
        return std::nullopt;
      }
      if (!raw.at("version").is_number_integer()) {
        return std::nullopt;
      }
      const auto& load_json = raw.at("load");
      if (!load_json.is_object()) {
        return std::nullopt;
      }
      for (const char* field : {"cpu", "gpu", "disk", "observed_at_ms"}) {
        if (!load_json.contains(field)) {
          return std::nullopt;
        }
      }
      for (const char* field : {"cpu", "gpu", "disk"}) {
        if (!load_json.at(field).is_number()) {
          return std::nullopt;
        }
      }
      if (!load_json.at("observed_at_ms").is_number_integer()) {
        return std::nullopt;
      }

      const std::string node_name = raw.at("node_name").get<std::string>();
      if (node_name.empty() || node_name.size() > kMaxNodeNameLength) {
        continue;  // drop a malformed identity; keep the rest of the view
      }

      GossipControllerState entry;
      entry.node_name = node_name;
      entry.controller_url = raw.at("controller_url").get<std::string>();
      if (entry.controller_url.size() > kMaxControllerUrlLength) {
        continue;
      }
      const std::int64_t raw_version = raw.at("version").get<std::int64_t>();
      entry.version = raw_version < 0 ? 0
                                      : static_cast<std::uint64_t>(raw_version);
      // Additive: absent in older payloads -> 0 (a CPU-only, degree-0 node).
      if (raw.contains("gpu_count") && !raw.at("gpu_count").is_number_integer()) {
        return std::nullopt;
      }
      entry.gpu_count = raw.value("gpu_count", 0);
      if (raw.contains("direct_connections") &&
          !raw.at("direct_connections").is_number_integer()) {
        return std::nullopt;
      }
      entry.direct_connections = raw.value("direct_connections", 0);
      // Additive: absent in older payloads -> -1 (machine capacity unknown).
      if (raw.contains("machine_count") && !raw.at("machine_count").is_number_integer()) {
        return std::nullopt;
      }
      entry.machine_count = raw.value("machine_count", -1);
      if (raw.contains("idle_machine_count") &&
          !raw.at("idle_machine_count").is_number_integer()) {
        return std::nullopt;
      }
      entry.idle_machine_count = raw.value("idle_machine_count", -1);
      // Additive capability fields: absent in older payloads -> empty/0
      // (not reported; a task that requires one of them is then not
      // delegated to this controller).
      if (raw.contains("platform") && !raw.at("platform").is_string()) {
        return std::nullopt;
      }
      entry.platform = raw.value("platform", std::string{});
      if (entry.platform.size() > kMaxNodeNameLength) {
        continue;  // drop an oversized identity field; keep the rest
      }
      if (raw.contains("model") && !raw.at("model").is_string()) {
        return std::nullopt;
      }
      entry.model = raw.value("model", std::string{});
      if (entry.model.size() > kMaxNodeNameLength) {
        continue;
      }
      if (raw.contains("memory_bytes") &&
          !raw.at("memory_bytes").is_number_integer()) {
        return std::nullopt;
      }
      const auto raw_memory =
          raw.value("memory_bytes", static_cast<std::int64_t>(0));
      entry.memory_bytes = raw_memory < 0 ? 0 : raw_memory;

      NodeLoadSnapshot load;
      load.node_name = node_name;
      load.cpu = SanitizeLoadDimension(load_json.at("cpu").get<double>());
      load.gpu = SanitizeLoadDimension(load_json.at("gpu").get<double>());
      load.disk = SanitizeLoadDimension(load_json.at("disk").get<double>());
      load.observed_at_ms = load_json.at("observed_at_ms").get<std::int64_t>();
      DeriveMinMax(load);
      entry.load = load;

      view.emplace(std::move(node_name), std::move(entry));
    }
    return view;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

GossipView ParseGossipSeed(const std::string& raw) {
  GossipView view;
  std::size_t start = 0;
  while (start <= raw.size()) {
    const std::size_t comma = raw.find(',', start);
    const std::string token = Trim(
        comma == std::string::npos ? raw.substr(start)
                                   : raw.substr(start, comma - start));
    if (!token.empty()) {
      const std::size_t eq = token.find('=');
      if (eq != std::string::npos && eq > 0) {
        const std::string name = Trim(token.substr(0, eq));
        const std::string url = Trim(token.substr(eq + 1));
        if (!name.empty() && name.size() <= kMaxNodeNameLength &&
            !url.empty() && url.size() <= kMaxControllerUrlLength) {
          GossipControllerState entry;
          entry.node_name = name;
          entry.controller_url = url;
          entry.load.node_name = name;
          entry.load.observed_at_ms = 0;  // placeholder: not yet classifiable
          entry.version = 0;             // placeholder: any self-report beats it
          view[name] = std::move(entry);
        }
      }
    }
    if (comma == std::string::npos) {
      break;
    }
    start = comma + 1;
  }
  return view;
}

const GossipView& SeedGossipView() {
  // Default bootstrap view: EMPTY. The operator-configured seed is parsed via
  // ParseGossipSeed (NAIM_CONTROLLER_GOSIP_SEEDS) and passed to the gossip
  // service; this stays as the empty fallback so a controller with no seed
  // starts knowing only itself and learns the network when a peer contacts it.
  static const GossipView kSeed{};
  return kSeed;
}

}  // namespace naim
