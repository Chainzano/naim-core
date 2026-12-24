#pragma once

#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "naim/api/http/controller_http_route_handler.h"
#include "naim/planning/node_selection_config.h"
#include "naim/control/planning/gossip_network_snapshot_source.h"
#include "naim/control/planning/gossip_service.h"
#include "naim/control/planning/network_leader_state.h"

namespace naim::controller {

// PlanningRoutes authenticates peer messages before dispatch. The leader
// proposes a target and confirms that proposal to the target. Both peers
// must already have an active approval for the operation. Only loopback
// clients may read the local leader state.
class DelegationLeaderRouteHandler final : public IControllerHttpRouteHandler {
 public:
  using Json = nlohmann::json;
  // POST `body` to `url` + `path`, return the parsed JSON response body.
  // Throws on transport failure or a non-JSON body.
  using Send =
      std::function<Json(const std::string& url, const std::string& path,
                         const Json& body)>;

  DelegationLeaderRouteHandler(NetworkLeaderState* leader, GossipService* gossip,
                               GossipNetworkSnapshotSource* source,
                               std::string self_url, Send send,
                               std::function<Json()> self_identity,
                               std::function<void(const Json&)> approve,
                               naim::LeaderPairingPolicyConfig policy =
                                   naim::LeaderPairingPolicyConfig{});

  std::optional<HttpResponse> TryHandle(
      const std::string& db_path, const std::string& default_artifacts_root,
      const RoutedRequest& routed) const override;

  // Test seam: the clock used for proposal expiry and snapshot capture.
  void SetClock(std::function<std::int64_t()> clock);
  // Test seam: the leader state (the handler is often constructed before the
  // leader state exists in the caller's member-init list).
  void SetLeader(NetworkLeaderState* leader) { leader_ = leader; }

  // Operator diagnostics (pre-auth on purpose): the current leader identity
  // and journal AGGREGATES only — never requester fingerprints.
  Json LeaderStateSnapshot() const;

 private:
  struct Proposal {
    std::string requester_fingerprint;
    std::string target_name;
    std::string operation;
    std::int64_t expires_ms = 0;
  };
  // Requires mutex_. Records a leader proposal; bounded and self-pruning.
  void RecordProposalLocked(const Proposal& proposal) const;
  // Requires mutex_. True when a live proposal matches the triple.
  bool ProposalExistsLocked(const std::string& requester_fingerprint,
                            const std::string& target_name,
                            const std::string& operation) const;

  // Requires mutex_. Live proposal counts backing the quotas: per requester
  // (spam cap) and per target (soft reservation cap).
  std::size_t OutstandingForRequesterLocked(
      const std::string& requester_fingerprint) const;
  std::size_t OutstandingForTargetLocked(const std::string& target_name) const;

  NetworkLeaderState* leader_;
  GossipService* gossip_;
  GossipNetworkSnapshotSource* source_;
  std::string self_url_;
  Send send_;
  std::function<Json()> self_identity_;
  std::function<void(const Json&)> approve_;
  std::function<std::int64_t()> clock_;
  // Journal budgets and pairing policy: input parameters with compile-time
  // defaults, overridable per controller via the settings table.
  naim::LeaderPairingPolicyConfig policy_;
  mutable std::mutex mutex_;
  mutable std::vector<Proposal> proposals_;
};

}  // namespace naim::controller
