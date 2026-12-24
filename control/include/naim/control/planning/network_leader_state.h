#pragma once

#include <mutex>
#include <optional>
#include <string>

#include "naim/planning/network_leader_election.h"
#include "naim/planning/network_snapshot.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The ControllerStore settings key that persists the elected network leader,
// so leadership survives a controller restart instead of flapping.
inline constexpr const char kNetworkLeaderSettingKey[] =
    "controller_network_leader";

// Owns the controller-network leader for ONE controller. It re-elects the
// leader from a freshly captured network snapshot (the pure
// ElectNetworkLeader) and PERSISTS the result to the ControllerStore, writing
// only when the leader actually changed (with a log line). Startup loads the
// last persisted leader first, so there is no empty window where the node
// believes there is no leader.
//
// Thread-safety: the reconcile worker (background) calls Reconcile/Load and
// request handlers read CurrentLeader/IsLocalLeader concurrently; the state is
// guarded by a mutex. The caller owns the ControllerStore and serialises its
// own store access (this type does not lock the store).
class NetworkLeaderState {
 public:
  explicit NetworkLeaderState(std::string controller_name);

  // Load the persisted leader (nullopt if none). Call once at startup, before
  // the first reconcile, so the leadership is known without an empty window.
  void Load(naim::ControllerStore& store);

  // Re-elect from a captured snapshot. Persists + records a change (and logs
  // it) only when the elected leader differs from the current one. Returns the
  // election result.
  naim::LeaderElectionResult Reconcile(naim::ControllerStore& store,
                                       const naim::NetworkSnapshot& snapshot);

  // Thread-safe reads for request handlers / the UI.
  std::optional<std::string> CurrentLeader() const;
  bool IsLocalLeader() const;  // true when THIS controller is the leader
  const std::string& ControllerName() const { return controller_name_; }

 private:
  std::string controller_name_;
  mutable std::mutex mu_;
  std::optional<std::string> leader_;
};

}  // namespace naim::controller