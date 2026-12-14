#include "runtime/replica_affinity_router.h"

#include <algorithm>
#include <functional>
#include <limits>

#include <nlohmann/json.hpp>

namespace naim::infer {

ReplicaAffinityRouter::ReplicaAffinityRouter(std::size_t capacity)
    : capacity_(std::max<std::size_t>(capacity, 1)) {}

std::vector<std::uint64_t> ReplicaAffinityRouter::PrefixHashes(
    const std::string& body) const {
  const auto request = nlohmann::json::parse(body, nullptr, false);
  if (!request.is_object() || !request.contains("messages") ||
      !request.at("messages").is_array()) {
    return {};
  }
  // The chat template puts the tools before the messages.
  const std::hash<std::string> hash;
  std::uint64_t chain = hash(request.value("tools", nlohmann::json()).dump());
  std::vector<std::uint64_t> hashes;
  hashes.reserve(request.at("messages").size());
  for (const auto& message : request.at("messages")) {
    chain = hash(std::to_string(chain) + message.dump());
    hashes.push_back(chain);
  }
  return hashes;
}

std::string ReplicaAffinityRouter::Acquire(
    const std::vector<std::string>& routable, const std::string& body) {
  if (routable.empty()) {
    return {};
  }
  const auto hashes = PrefixHashes(body);
  const std::lock_guard lock(mutex_);
  const auto open = [this](const std::string& upstream) {
    const auto found = open_.find(upstream);
    return found == open_.end() ? 0 : found->second;
  };
  // The routable replica with the fewest open requests, in turn on a tie.
  std::string least;
  int least_open = std::numeric_limits<int>::max();
  const std::uint64_t start = turn_++;
  for (std::size_t index = 0; index < routable.size(); ++index) {
    const auto& upstream = routable[(start + index) % routable.size()];
    if (open(upstream) < least_open) {
      least = upstream;
      least_open = open(upstream);
    }
  }
  std::string chosen = least;
  for (auto hash = hashes.rbegin(); hash != hashes.rend(); ++hash) {
    const auto owner = owners_.find(*hash);
    if (owner == owners_.end() ||
        std::find(routable.begin(), routable.end(), owner->second.upstream) ==
            routable.end()) {
      continue;
    }
    if (open(owner->second.upstream) < kBusyRequests ||
        open(owner->second.upstream) <= least_open) {
      chosen = owner->second.upstream;
    }
    break;
  }
  ++open_[chosen];
  Remember(hashes, chosen);
  return chosen;
}

void ReplicaAffinityRouter::Release(const std::string& upstream) {
  const std::lock_guard lock(mutex_);
  const auto found = open_.find(upstream);
  if (found != open_.end() && --found->second <= 0) {
    open_.erase(found);
  }
}

void ReplicaAffinityRouter::Remember(const std::vector<std::uint64_t>& hashes,
                                     const std::string& upstream) {
  for (const auto hash : hashes) {
    const std::uint64_t stamp = ++stamp_;
    owners_[hash] = Owner{upstream, stamp};
    order_.emplace_back(hash, stamp);
  }
  // The oldest records go first. A record that a later request renewed
  // keeps its newer entry.
  while (owners_.size() > capacity_ && !order_.empty()) {
    const auto [hash, stamp] = order_.front();
    order_.pop_front();
    const auto owner = owners_.find(hash);
    if (owner != owners_.end() && owner->second.stamp == stamp) {
      owners_.erase(owner);
    }
  }
  // Renewed records leave old entries in the order. Rebuild it when they
  // are most of it.
  if (order_.size() > 4 * capacity_) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> live;
    live.reserve(owners_.size());
    for (const auto& [hash, owner] : owners_) {
      live.emplace_back(hash, owner.stamp);
    }
    std::sort(live.begin(), live.end(), [](const auto& left, const auto& right) {
      return left.second < right.second;
    });
    order_.assign(live.begin(), live.end());
  }
}

}  // namespace naim::infer
