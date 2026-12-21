#pragma once

#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

#include "naim/planning/node_selection.h"

namespace naim {

// Contract version of the persisted network-snapshot payload. Additive
// evolution: newer payloads may carry extra fields (parsers of this
// version ignore them); a payload with a different contract_version is
// rejected whole.
inline constexpr int kNetworkSnapshotContractVersion = 1;

// A point-in-time view of the network from one controller's perspective:
// the state of every node (at the L2 level: every controller) the
// capturing source knew about, keyed by node name.
//
// The snapshot is the direct input of INodeSelector::Select —
// AsNodeStates yields the ready-to-rank state list (deterministic,
// name-sorted order) — and the persisted, self-contained record of
// "what this controller saw at time T" (L2 observability, auditing past
// selection decisions).
struct NetworkSnapshot {
  // Unix millis the snapshot was captured at; 0 means not stamped (a
  // draft is invalid for persistence).
  std::int64_t captured_at_ms = 0;
  // The controller that captured (and owns) this view.
  std::string controller_name;
  // Node states keyed by node name.
  std::map<std::string, NodeState> nodes;

  // The node states in deterministic (name-sorted) order — ready to pass
  // to INodeSelector::Select.
  std::vector<NodeState> AsNodeStates() const;
};

// Structural equality (full header + every node state).
bool operator==(const NetworkSnapshot& a, const NetworkSnapshot& b);

// Provides the current states of the nodes the implementation knows
// about. The source owns the "universe" decision: a local source
// reports the local controller's own state plus the peers it discovered;
// a global source merges validated peer reports. Returned
// states must carry controller_name and must be freshness-classified
// (stale) at now_ms, as the selector contract requires of any producer.
class INetworkSnapshotSource {
 public:
  virtual ~INetworkSnapshotSource() = default;

  virtual std::vector<NodeState> CurrentNodeStates(std::int64_t now_ms) const = 0;
};

// Append-only persistence for collected network snapshots. Save stores a
// new capture and never modifies or deletes existing ones; LoadLatest
// returns the most recent capture (by captured_at_ms, then insertion
// order) or nullopt when nothing has been stored.
class INetworkSnapshotStore {
 public:
  virtual ~INetworkSnapshotStore() = default;

  // Stores the snapshot; false when the store rejects it (e.g. an
  // unstamped or unowned snapshot).
  virtual bool Save(const NetworkSnapshot& snapshot) = 0;

  virtual std::optional<NetworkSnapshot> LoadLatest() const = 0;
};

// Pure collection algorithm: asks the source for the current node states
// at now_ms and folds them into a NetworkSnapshot owned by
// controller_name. Rules:
//   - captured_at_ms is stamped with now_ms;
//   - states with an empty node name (load.node_name) are ignored;
//   - duplicate node names: first occurrence wins (the same rule as
//     INodeSelector::Select);
//   - the resulting map is keyed by node name, so iteration (and
//     AsNodeStates) is deterministic.
NetworkSnapshot CollectNetworkSnapshot(
    const INetworkSnapshotSource& source, const std::string& controller_name,
    std::int64_t now_ms);

// Capture = collect + persist: builds the snapshot exactly like
// CollectNetworkSnapshot and stores it. The returned snapshot is the
// collected one regardless of whether Save succeeded (a persistence
// failure must not lose the in-memory view).
NetworkSnapshot CaptureNetworkSnapshot(
    const INetworkSnapshotSource& source, INetworkSnapshotStore& store,
    const std::string& controller_name, std::int64_t now_ms);

// Wire codec (nlohmann::json). Total on its input: Serialize never
// throws; Parse returns std::nullopt for malformed or non-object input
// instead of throwing. The payload is the full snapshot (header plus all
// node states), so one stored row is self-contained.
nlohmann::json SerializeNetworkSnapshot(const NetworkSnapshot& snapshot);
std::optional<NetworkSnapshot> ParseNetworkSnapshot(const nlohmann::json& json);

}  // namespace naim