#include "naim/planning/node_freshness.h"

namespace naim {

NodeSnapshotState ClassifySnapshot(std::int64_t observed_at_ms,
                                   std::int64_t now_ms,
                                   const NodeFreshnessPolicy& policy) {
  if (observed_at_ms <= 0)
    return NodeSnapshotState::kUnknown;
  if (now_ms - observed_at_ms > policy.max_age_ms)
    return NodeSnapshotState::kStale;
  return NodeSnapshotState::kFresh;
}

bool NodeLoadRegistry::Update(const std::string& node_name,
                              NodeLoadSnapshot snapshot) {
  if (node_name.empty())
    return false;
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = snapshots_.find(node_name);
  if (it != snapshots_.end()) {
    if (snapshot.observed_at_ms < it->second.observed_at_ms) {
      // Out-of-order (older) frame: rejected.
      return false;
    }
    // The documented contract: the stored snapshot is REPLACED by the one
    // that is at least as fresh (emplace alone would keep the old value).
    it->second = std::move(snapshot);
    return true;
  }
  snapshots_.emplace(node_name, std::move(snapshot));
  return true;
}

std::optional<NodeLoadSnapshot> NodeLoadRegistry::Snapshot(
    const std::string& node_name, std::int64_t now_ms,
    const NodeFreshnessPolicy& policy) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = snapshots_.find(node_name);
  if (it == snapshots_.end())
    return std::nullopt;
  const auto state =
      ClassifySnapshot(it->second.observed_at_ms, now_ms, policy);
  if (state == NodeSnapshotState::kUnknown)
    return std::nullopt;
  NodeLoadSnapshot snapshot = it->second;
  snapshot.stale = state == NodeSnapshotState::kStale;
  return snapshot;
}

std::vector<NodeLoadSnapshot> NodeLoadRegistry::All(
    std::int64_t now_ms, const NodeFreshnessPolicy& policy) const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<NodeLoadSnapshot> result;
  result.reserve(snapshots_.size());
  for (const auto& entry: snapshots_) {
    NodeLoadSnapshot snapshot = entry.second;
    snapshot.stale =
        ClassifySnapshot(snapshot.observed_at_ms, now_ms, policy) !=
        NodeSnapshotState::kFresh;
    result.push_back(std::move(snapshot));
  }
  return result;
}

}  // namespace naim
