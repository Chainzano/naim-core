#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "naim/planning/node_load.h"

namespace naim {

// Freshness classification of a node load snapshot.
enum class NodeSnapshotState {
  kUnknown,  // cannot be classified (missing timestamp)
  kStale,    // older than the policy's max age
  kFresh,    // recent enough to be trusted
};

// Policy for classifying snapshot freshness. The default max age matches the
// delegation observed_at window (60 s).
struct NodeFreshnessPolicy {
  std::int64_t max_age_ms = 60000;
};

// Classifies a snapshot by age: observed_at <= 0 is kUnknown (not
// freshness-classified), age > max_age_ms is kStale, otherwise kFresh. A
// slightly future observed_at (clock skew) classifies as kFresh.
NodeSnapshotState ClassifySnapshot(
    std::int64_t observed_at_ms, std::int64_t now_ms,
    const NodeFreshnessPolicy& policy = NodeFreshnessPolicy{});

// Latest known NodeLoadSnapshot per node, with freshness classification.
//
// Selection rule baked in: a node with no stored snapshot, or whose snapshot
// cannot be freshness-classified, is *not* a candidate — missing data is
// never treated as "free" (load = 0).
class NodeLoadRegistry {
 public:
  // Stores the snapshot for the node when its observed_at is at least as
  // fresh as the currently stored one (monotonic observed_at; out-of-order
  // older frames are rejected). Returns false for empty node names and for
  // rejected snapshots.
  bool Update(const std::string& node_name, NodeLoadSnapshot snapshot);

  // Latest snapshot for the node with `stale` classified, or nullopt when
  // the node is unknown or its snapshot cannot be freshness-classified.
  std::optional<NodeLoadSnapshot> Snapshot(
      const std::string& node_name, std::int64_t now_ms,
      const NodeFreshnessPolicy& policy = NodeFreshnessPolicy{}) const;

  // All stored snapshots (sorted by node name) with `stale` classified.
  // Snapshots that cannot be freshness-classified are marked stale.
  std::vector<NodeLoadSnapshot> All(
      std::int64_t now_ms,
      const NodeFreshnessPolicy& policy = NodeFreshnessPolicy{}) const;

 private:
  mutable std::mutex mutex_;
  std::map<std::string, NodeLoadSnapshot> snapshots_;
};

}  // namespace naim
