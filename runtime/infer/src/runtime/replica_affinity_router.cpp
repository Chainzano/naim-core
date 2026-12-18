#include "naim/runtime/infer/runtime/replica_affinity_router.h"

#include <algorithm>
#include <functional>
#include <limits>

#include <nlohmann/json.hpp>

namespace naim::infer {

ReplicaAffinityRouter::ReplicaAffinityRouter(std::size_t capacity)
    : capacity_(std::max<std::size_t>(capacity, 1)) {}

namespace {

// Bytes of serialized request text per prompt token before a measurement
// (Qwen chat requests on gpu01 were 3.5).
constexpr double kDefaultBytesPerToken = 3.5;
// Weight of a new sample in the exponential means.
constexpr double kSampleWeight = 0.3;

double Mean(double current, double sample) {
  return current <= 0 ? sample : current + kSampleWeight * (sample - current);
}

}  // namespace

std::vector<ReplicaAffinityRouter::PrefixPoint>
ReplicaAffinityRouter::PrefixPoints(const std::string& body) const {
  const auto request = nlohmann::json::parse(body, nullptr, false);
  if (!request.is_object() || !request.contains("messages") ||
      !request.at("messages").is_array()) {
    return {};
  }
  // The chat template puts the tools before the messages.
  const std::hash<std::string> hash;
  const auto tools = request.value("tools", nlohmann::json()).dump();
  std::uint64_t chain = hash(tools);
  std::size_t bytes = tools.size();
  std::vector<PrefixPoint> points;
  points.reserve(request.at("messages").size());
  for (const auto& message : request.at("messages")) {
    const auto text = message.dump();
    chain = hash(std::to_string(chain) + text);
    bytes += text.size();
    points.push_back(PrefixPoint{chain, bytes});
  }
  return points;
}

std::vector<std::uint64_t> ReplicaAffinityRouter::PrefixHashes(
    const std::string& body) const {
  std::vector<std::uint64_t> hashes;
  for (const auto& point : PrefixPoints(body)) {
    hashes.push_back(point.hash);
  }
  return hashes;
}

std::optional<ReplicaAffinityRouter::PromptTiming>
ReplicaAffinityRouter::ParseTimings(const std::string& json) {
  const auto timings = nlohmann::json::parse(json, nullptr, false);
  if (!timings.is_object()) {
    return std::nullopt;
  }
  const auto number = [&](const char* key) -> std::optional<double> {
    const auto found = timings.find(key);
    if (found == timings.end() || !found->is_number()) {
      return std::nullopt;
    }
    return found->get<double>();
  };
  const auto prompt_n = number("prompt_n");
  const auto prompt_ms = number("prompt_ms");
  if (!prompt_n || !prompt_ms || *prompt_n < 0 || *prompt_ms < 0) {
    return std::nullopt;
  }
  PromptTiming timing;
  timing.prompt_tokens = static_cast<std::int64_t>(*prompt_n);
  timing.prompt_ms = *prompt_ms;
  timing.cached_tokens =
      static_cast<std::int64_t>(std::max(0.0, number("cache_n").value_or(0)));
  timing.predicted_ms = std::max(0.0, number("predicted_ms").value_or(0));
  return timing;
}

void ReplicaAffinityRouter::Observe(const std::string& upstream,
                                    std::size_t request_bytes,
                                    const PromptTiming& timing) {
  const std::lock_guard lock(mutex_);
  auto& speed = speeds_[upstream];
  speed.request_ms = Mean(speed.request_ms, timing.prompt_ms + timing.predicted_ms);
  const auto tokens = timing.prompt_tokens + timing.cached_tokens;
  if (tokens > 0 && request_bytes > 0) {
    bytes_per_token_ =
        Mean(bytes_per_token_, static_cast<double>(request_bytes) /
                                   static_cast<double>(tokens));
  }
  if (timing.prompt_tokens >= kMinSpeedSampleTokens && timing.prompt_ms > 0) {
    speed.tokens_per_ms =
        Mean(speed.tokens_per_ms,
             static_cast<double>(timing.prompt_tokens) / timing.prompt_ms);
  }
}

std::string ReplicaAffinityRouter::LowestCost(
    const std::vector<std::string>& routable,
    const std::vector<PrefixPoint>& points, std::size_t total_bytes) const {
  for (const auto& upstream : routable) {
    const auto found = speeds_.find(upstream);
    if (found == speeds_.end() || found->second.tokens_per_ms <= 0) {
      return {};
    }
  }
  // The recorded prefix of each replica: the longest prefix that it
  // received last.
  std::unordered_map<std::string, std::size_t> cached;
  for (auto point = points.rbegin(); point != points.rend(); ++point) {
    const auto owner = owners_.find(point->hash);
    if (owner != owners_.end()) {
      cached.try_emplace(owner->second.upstream, point->bytes);
    }
  }
  const double bytes_per_token =
      bytes_per_token_ > 0 ? bytes_per_token_ : kDefaultBytesPerToken;
  std::string best;
  double best_cost = std::numeric_limits<double>::max();
  for (const auto& upstream : routable) {
    const auto& speed = speeds_.at(upstream);
    const auto prefix = cached.find(upstream);
    const std::size_t known = prefix == cached.end() ? 0 : prefix->second;
    const double missing_tokens =
        static_cast<double>(total_bytes - std::min(known, total_bytes)) /
        bytes_per_token;
    const auto open = open_.find(upstream);
    const double queue_ms =
        (open == open_.end() ? 0 : open->second) * speed.request_ms;
    const double cost = missing_tokens / speed.tokens_per_ms + queue_ms;
    if (cost < best_cost) {
      best = upstream;
      best_cost = cost;
    }
  }
  return best;
}

std::string ReplicaAffinityRouter::Acquire(
    const std::vector<std::string>& routable, const std::string& body) {
  if (routable.empty()) {
    return {};
  }
  const auto points = PrefixPoints(body);
  std::vector<std::uint64_t> hashes;
  hashes.reserve(points.size());
  for (const auto& point : points) {
    hashes.push_back(point.hash);
  }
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
  std::string chosen = points.empty()
                           ? std::string{}
                           : LowestCost(routable, points, points.back().bytes);
  for (auto hash = hashes.rbegin(); chosen.empty() && hash != hashes.rend();
       ++hash) {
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
  if (chosen.empty()) {
    chosen = least;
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
