#pragma once

#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

namespace naim::controller {

// The leader proposes an already approved target. The target checks the
// proposal with the leader and verifies the existing requester policy.
// Production messages use the authenticated planning channel.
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

  // Return a preference for an approved peer, or an empty object.
  Json PairForTask(const Json& task);

 private:
  Send send_;
  std::function<Json()> self_identity_;
  std::string self_endpoint_;
};

}  // namespace naim::controller
