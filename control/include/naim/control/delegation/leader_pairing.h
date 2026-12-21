#pragma once

#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

namespace naim::controller {

// Follower-side leader pairing (the dynamic replacement for the
// administrator-assigned delegate list). When the local controller is full,
// the delegating side asks the elected network leader which controller should
// execute the task (POST /api/v1/leader/target), then pairs with
// the proposed controller through its network-pair route
// (POST /api/v1/leader/pair): the target confirms the leader's
// naming against the leader's proposal journal before approving the requester
// (no token or signature — the leader's journal is the trust anchor), and
// returns its own identity/endpoint/policy so the requester can mark it as a
// pair through the existing approval API.
//
// The transport, the self identity and the leader endpoint are injected, so
// the whole flow is testable without a network.
class LeaderPairing final {
 public:
  using Json = nlohmann::json;
  // POST `body` to `url` + `path` and return the parsed JSON response body.
  // Throws on transport failure or a non-JSON body.
  using Send = std::function<Json(const std::string& url,
                                  const std::string& path, const Json& body)>;

  LeaderPairing(Send send, std::function<Json()> self_identity,
                std::string self_endpoint);

  // Current leader endpoint (nullopt when no leader is known yet). Set by the
  // wiring from the local NetworkLeaderState + gossip view.
  std::function<std::optional<std::string>()> leader_endpoint;

  // Ask the leader for a delegation target and pair with it. Returns the
  // approval payload ({identity, endpoint, policy}) ready for
  // TaskDelegation::Approve, or an empty object when no pairing could be
  // established (unknown leader, no target, unreachable peer, refused pair).
  // Never throws.
  Json PairForTask(const Json& task);

 private:
  Send send_;
  std::function<Json()> self_identity_;
  std::string self_endpoint_;
};

}  // namespace naim::controller
