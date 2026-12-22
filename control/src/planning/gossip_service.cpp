#include "naim/control/planning/gossip_service.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace naim::controller {

GossipService::GossipService(std::string controller_name,
                             std::string controller_url, Transport transport,
                             SelfLoad self_load, std::int64_t interval_ms,
                             std::size_t peers_per_round, naim::GossipView seed)
    : controller_name_(std::move(controller_name)),
      controller_url_(std::move(controller_url)),
      transport_(std::move(transport)),
      self_load_(std::move(self_load)),
      interval_ms_(interval_ms),
      peers_per_round_(peers_per_round),
      view_(std::move(seed)) {}

GossipService::~GossipService() { Stop(); }

void GossipService::Start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true)) {
    return;  // already running
  }
  thread_ = std::thread([this]() { Loop(); });
}

void GossipService::Stop() {
  {
    std::lock_guard<std::mutex> lock(stop_mutex_);
    running_.store(false);
  }
  stop_cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
}

void GossipService::Loop() {
  std::unique_lock<std::mutex> lock(stop_mutex_);
  while (running_.load()) {
    RunRound();
    // Wait for the interval OR a stop request (Stop flips running_ and
    // notifies, so shutdown is prompt regardless of the interval length).
    stop_cv_.wait_for(lock,
                      std::chrono::milliseconds(std::max<int64_t>(interval_ms_, 1)),
                      [this]() { return !running_.load(); });
  }
}

void GossipService::RecordSelfLocked(const naim::NodeState& self) {
  naim::NodeLoadSnapshot self_load = self.load;
  if (self_load.node_name.empty()) {
    self_load.node_name = controller_name_;
  }
  // Advance the Lamport clock: the local self-state always outranks any state
  // this node has seen (MergeLocked raises lamport_ to the max it has seen).
  ++lamport_;
  naim::GossipControllerState entry;
  entry.node_name = controller_name_;
  entry.controller_url = controller_url_;
  entry.load = self_load;
  entry.version = lamport_;
  // Advertise the fleet GPU count (from the fresh self-state) and how many
  // controllers this node can reach directly (its reachable view size), so
  // peers can rank it for leader election.
  entry.gpu_count = self.gpu_count;
  entry.direct_connections =
      naim::CountDirectConnections(view_, controller_name_);
  // Fleet machine capacity and the reported platform/model/memory travel
  // with the self-state, so peers can match delegation requirements and
  // rank machine-granular headroom.
  entry.machine_count = self.machine_count;
  entry.idle_machine_count = self.idle_machine_count;
  entry.platform = self.platform;
  entry.model = self.model;
  entry.memory_bytes = self.memory_bytes;
  view_[controller_name_] = entry;
}

void GossipService::MergeLocked(const naim::GossipView& incoming) {
  const auto merged = naim::MergeGossipView(view_, incoming);
  view_ = std::move(merged.view);
  lamport_ = std::max(lamport_, merged.max_version);
}

void GossipService::RunRound() {
  const naim::NodeState self_state =
      self_load_ ? self_load_() : naim::NodeState{};

  // Record self + pick the random peers, under the lock (rng_ is guarded).
  naim::GossipView my_view;
  std::vector<std::string> chosen;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    RecordSelfLocked(self_state);
    my_view = view_;

    std::vector<std::string> candidates;
    candidates.reserve(view_.size());
    for (const auto& [name, entry] : view_) {
      if (name == controller_name_) {
        continue;
      }
      if (entry.controller_url.empty() ||
          entry.controller_url == controller_url_) {
        continue;
      }
      candidates.push_back(entry.controller_url);
    }
    const std::size_t count =
        (peers_per_round_ == 0 || peers_per_round_ >= candidates.size())
            ? candidates.size()
            : peers_per_round_;
    // Partial Fisher-Yates: pick `count` distinct random peers.
    for (std::size_t i = 0; i < count; ++i) {
      const std::size_t j = i + rng_() % (candidates.size() - i);
      std::swap(candidates[i], candidates[j]);
      chosen.push_back(candidates[i]);
    }
  }

  if (chosen.empty()) {
    return;
  }

  // Push-pull each chosen peer (no lock: the transport blocks). A failed or
  // unreachable peer is skipped; a well-formed reply is merged back.
  const nlohmann::json my_view_json = naim::SerializeGossipView(my_view);
  for (const auto& url : chosen) {
    nlohmann::json remote;
    if (transport_) {
      try {
        remote = transport_(url, my_view_json);
      } catch (const std::exception&) {
        continue;  // unreachable peer: skip
      }
    }
    // ParseGossipView is total: a null / non-view / malformed reply yields
    // nullopt and is simply skipped (an unreachable or silent peer).
    if (const auto parsed = naim::ParseGossipView(remote)) {
      std::lock_guard<std::mutex> lock(mutex_);
      MergeLocked(*parsed);
    }
  }
}

naim::GossipView GossipService::View() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return view_;
}

nlohmann::json GossipService::HandleExchange(const nlohmann::json& remote_view) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (const auto parsed = naim::ParseGossipView(remote_view)) {
    MergeLocked(*parsed);
  }
  return naim::SerializeGossipView(view_);
}

}  // namespace naim::controller
