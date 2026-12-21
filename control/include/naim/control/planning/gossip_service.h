#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "naim/planning/controller_gossip.h"
#include "naim/planning/node_load.h"

namespace naim::controller {

// Background gossip that maintains each controller's view of the controller
// network (the list of controllers + their self-reported load). This replaces
// the host-local peer discovery (HostdPeerService) and the connector as the
// L2 membership source: the universe is the whole controller network, not the
// local network segment.
//
// Every interval the service (1) records the local controller's own load into
// the view (advancing its Lamport version) and (2) runs one gossip round: pick
// up to `peers_per_round` RANDOM controllers from the current view and push-
// pull the full view with each (POST the local serialized view to the peer's
// controller_url; the peer merges it via HandleExchange and returns its merged
// view, which is merged back). Because MergeGossipView is a commutative
// semilattice join, every controller converges to the same view in O(log N)
// rounds. A controller that stops gossiping ages out: its load's
// observed_at_ms freezes and is classified stale by the snapshot source.
//
// The transport and the self-load provider are injected, so the loop is fully
// testable without a network or a store. HandleExchange is the server side the
// controller HTTP endpoint forwards its request body to.
class GossipService {
 public:
  // Push the local full view (serialized) to the controller at `url` and
  // return the peer's merged view (serialized). A failed/unreachable peer
  // returns a non-view value (or throws) — the round simply skips it.
  using Transport =
      std::function<nlohmann::json(const std::string& url,
                                   const nlohmann::json& my_view)>;
  // The local controller's own self-state, pulled fresh each round. Returns
  // the full NodeState (load + gpu_count + controller identity) so the
  // service can advertise its fleet GPU count alongside its load; the
  // service itself derives direct_connections from its view.
  using SelfLoad = std::function<naim::NodeState()>;

  GossipService(std::string controller_name, std::string controller_url,
                Transport transport, SelfLoad self_load,
                std::int64_t interval_ms, std::size_t peers_per_round,
                naim::GossipView seed = naim::SeedGossipView());
  ~GossipService();
  GossipService(const GossipService&) = delete;
  GossipService& operator=(const GossipService&) = delete;

  // Start the background loop (no-op when already running).
  void Start();
  // Stop the loop and join the worker (idempotent).
  void Stop();
  // One gossip round: record self + push-pull the full view with up to
  // peers_per_round random peers. Thread-safe; used by the loop, tests and
  // manual triggers (a periodic re-election can call it directly).
  void RunRound();
  // The current merged view (a copy).
  naim::GossipView View() const;
  // The local controller's URL (for tests / routing).
  const std::string& Url() const { return controller_url_; }
  // Server side of the exchange: merge the incoming (remote) view into the
  // local view and return the local (merged) view serialized. The controller
  // HTTP endpoint forwards its request body here and replies with the result.
  nlohmann::json HandleExchange(const nlohmann::json& remote_view);

 private:
  void Loop();
  // Requires mutex_ held. Records the local self state (load + gpu_count)
  // with a bumped version and its direct_connections (the size of the view it
  // can reach directly), so peers can rank it for leader election.
  void RecordSelfLocked(const naim::NodeState& self);
  // Requires mutex_ held. Merges an incoming view into the local view.
  void MergeLocked(const naim::GossipView& incoming);

  std::string controller_name_;
  std::string controller_url_;
  Transport transport_;
  SelfLoad self_load_;
  std::int64_t interval_ms_;
  std::size_t peers_per_round_;

  mutable std::mutex mutex_;
  naim::GossipView view_;
  std::uint64_t lamport_ = 0;
  std::mt19937_64 rng_{std::random_device{}()};

  std::mutex stop_mutex_;
  std::condition_variable stop_cv_;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

}  // namespace naim::controller
