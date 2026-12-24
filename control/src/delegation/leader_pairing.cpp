#include "naim/control/delegation/leader_pairing.h"

namespace naim::controller {
namespace {
using Json = nlohmann::json;
}  // namespace

LeaderPairing::LeaderPairing(Send send, std::function<Json()> self_identity,
                             std::string self_endpoint)
    : send_(std::move(send)),
      self_identity_(std::move(self_identity)),
      self_endpoint_(std::move(self_endpoint)) {}

Json LeaderPairing::PairForTask(const Json& task) {
  const Json none = Json::object();
  if (!leader_endpoint)
    return none;
  const auto leader = leader_endpoint();
  if (!leader || leader->empty())
    return none;

  Json requester = Json::object();
  if (self_identity_) {
    try {
      const auto identity = self_identity_();
      if (identity.is_object())
        requester["identity"] = std::move(identity);
    } catch (const std::exception&) {
      return none;
    }
  }
  requester["endpoint"] = self_endpoint_;
  const Json request = {
      {"operation", task.value("operation", std::string{})},
      {"requirements", task.value("requirements", Json::object())},
      {"requester", std::move(requester)}};

  // 1. Ask the leader whom to delegate to.
  Json proposal;
  try {
    proposal = send_(*leader, "/api/v1/leader/target", request);
  } catch (const std::exception&) {
    return none;  // leader unreachable: the caller falls back to its peers
  }
  const auto target = proposal.is_object()
                          ? proposal.value("endpoint", std::string{})
                          : std::string{};
  if (target.empty())
    return none;

  // 2. Pair with the proposed controller: it confirms the leader's naming and
  //    returns the identity for comparison with the local approval.
  Json paired;
  try {
    paired = send_(target, "/api/v1/leader/pair",
                   {{"requester", request.at("requester")},
                    {"operation", request.at("operation")}});
  } catch (const std::exception&) {
    return none;
  }
  if (!paired.is_object() || paired.value("endpoint", Json()) != target ||
      !paired.contains("identity") ||
      !paired.contains("endpoint") || !paired.contains("policy"))
    return none;
  return {{"identity", paired.at("identity")},
          {"endpoint", paired.at("endpoint")},
          {"policy", paired.at("policy")}};
}

}  // namespace naim::controller
