#include "naim/api/delegation/leader_route.h"

#include "naim/api/http/route_actions.h"

#include "naim/planning/delegation_target.h"

#include <algorithm>
#include <chrono>
#include <iostream>

namespace naim::controller {
namespace {

using Json = nlohmann::json;

// The pair route asks the leader to confirm its naming over this path; the
// other three leader routes are matched by their route-table names.
constexpr auto kLeaderConfirmPath = "/api/v1/leader/confirm";

}  // namespace

namespace {
// A proposal names a requester for one operation for a short window: long
// enough to survive the follower's pair handshake, short enough that a stale
// proposal cannot outlive the network view it was made from. The window and
// every budget live in LeaderPairingPolicyConfig (input parameters with
// compile-time defaults, overridable per controller via the settings table);
// there is no second copy of any of them in this file.

HttpResponse Reply(int status, const Json& body) {
  return {status, "application/json", body.dump(),
          {{"Cache-Control", "no-store"}}};
}

std::int64_t Now() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool IsFingerprint(const std::string& value) {
  return value.size() == 64 &&
         value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

bool IsOperation(const std::string& value) {
  if (value.empty() || value.size() > 128)
    return false;
  return std::none_of(value.begin(), value.end(), [](unsigned char ch) {
    return !((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
             (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' ||
             ch == ':');
  });
}

}  // namespace

DelegationLeaderRouteHandler::DelegationLeaderRouteHandler(
    NetworkLeaderState* leader, GossipService* gossip,
    GossipNetworkSnapshotSource* source, std::string self_url, Send send,
    std::function<Json()> self_identity,
    std::function<void(const Json&)> approve,
    naim::LeaderPairingPolicyConfig policy)
    : leader_(leader),
      gossip_(gossip),
      source_(source),
      self_url_(std::move(self_url)),
      send_(std::move(send)),
      self_identity_(std::move(self_identity)),
      approve_(std::move(approve)),
      clock_(Now),
      policy_(std::move(policy)) {}

void DelegationLeaderRouteHandler::SetClock(
    std::function<std::int64_t()> clock) {
  clock_ = clock ? std::move(clock) : std::function<std::int64_t()>(Now);
}

void DelegationLeaderRouteHandler::RecordProposalLocked(
    const Proposal& proposal) const {
  const std::int64_t now = clock_();
  std::erase_if(proposals_, [now](const Proposal& entry) {
    return entry.expires_ms <= now;
  });
  proposals_.push_back(proposal);
  if (proposals_.size() > policy_.max_proposals)
    proposals_.erase(
        proposals_.begin(),
        proposals_.begin() +
            static_cast<long>(proposals_.size() - policy_.max_proposals));
}

bool DelegationLeaderRouteHandler::ProposalExistsLocked(
    const std::string& requester_fingerprint, const std::string& target_name,
    const std::string& operation) const {
  const std::int64_t now = clock_();
  return std::any_of(proposals_.begin(), proposals_.end(),
                     [&](const Proposal& entry) {
                       return entry.expires_ms > now &&
                              entry.requester_fingerprint ==
                                  requester_fingerprint &&
                              entry.target_name == target_name &&
                              entry.operation == operation;
                     });
}

std::optional<HttpResponse> DelegationLeaderRouteHandler::TryHandle(
    const std::string& db_path, const std::string& default_artifacts_root,
    const RoutedRequest& routed) const {
  (void)db_path;
  (void)default_artifacts_root;
  // The four pre-auth leader routes, each named once in the route table.
  // Matching goes through the table, so a wrong method on a known path is
  // answered with 405 instead of falling through to another handler.
  static const RouteActions<bool> target{{"peer.leader.target", true}};
  static const RouteActions<bool> confirm{{"peer.leader.confirm", true}};
  static const RouteActions<bool> pair{{"peer.leader.pair", true}};
  static const RouteActions<bool> state{{"leader.state", true}};
  const bool is_target = target.HasPath(routed);
  const bool is_confirm = confirm.HasPath(routed);
  const bool is_pair = pair.HasPath(routed);
  const bool is_state = state.HasPath(routed);
  if (!is_target && !is_confirm && !is_pair && !is_state)
    return std::nullopt;
  const HttpRequest& request = routed.http();
  if (is_state) {
    // Operator diagnostics: leader identity + journal aggregates only.
    if (request.method != "GET")
      return Reply(405, {{"error", "method_not_allowed"}});
    return Reply(200, LeaderStateSnapshot());
  }
  if (request.method != "POST")
    return Reply(405, {{"error", "method_not_allowed"}});
  if (request.body.size() > policy_.max_body_bytes)
    return Reply(413, {{"error", "message_too_large"}});
  Json body;
  try {
    body = Json::parse(request.body);
  } catch (const Json::exception&) {
    return Reply(422, {{"error", "invalid_request"}});
  }
  if (!body.is_object())
    return Reply(422, {{"error", "invalid_request"}});

  if (is_confirm) {
    if (leader_ == nullptr)
      return Reply(503, {{"error", "leader_state_unavailable"}});
    const auto requester = body.value("requester_fingerprint", std::string{});
    const auto target = body.value("controller_name", std::string{});
    const auto operation = body.value("operation", std::string{});
    if (!IsFingerprint(requester) || !IsOperation(operation))
      return Reply(422, {{"error", "invalid_request"}});
    // Fencing: a deposed leader must not confirm from its stale journal.
    if (!leader_->IsLocalLeader()) {
      std::cerr << "delegation leader_confirm rejected reason=not_leader\n";
      return Reply(409,
                   {{"error", "not_leader"},
                    {"leader", leader_->CurrentLeader().value_or("")}});
    }
    std::lock_guard lock(mutex_);
    const bool approved = ProposalExistsLocked(requester, target, operation);
    std::cerr << "delegation leader_confirm approved=" << (approved ? 1 : 0)
              << " requester=" << requester.substr(0, 16) << " target="
              << target << " operation=" << operation << "\n";
    return Reply(200, {{"approved", approved}});
  }

  if (is_target) {
    if (leader_ == nullptr || gossip_ == nullptr || source_ == nullptr)
      return Reply(503, {{"error", "leader_state_unavailable"}});
    if (!leader_->IsLocalLeader())
      return Reply(409,
                   {{"error", "not_leader"},
                    {"leader", leader_->CurrentLeader().value_or("")}});
    const auto operation = body.value("operation", std::string{});
    const auto requester = body.contains("requester")
                               ? body.at("requester")
                               : Json::object();
    const auto identity =
        requester.contains("identity") ? requester.at("identity") : Json();
    const auto fingerprint =
        identity.is_object() ? identity.value("fingerprint", std::string{})
                             : std::string{};
    if (!IsOperation(operation) || !IsFingerprint(fingerprint))
      return Reply(422, {{"error", "invalid_request"}});
    if (!requester.contains("endpoint") || !requester.at("endpoint").is_string() ||
        requester.at("endpoint").get_ref<const std::string&>().empty())
      return Reply(422, {{"error", "invalid_request"}});
    const auto& endpoint = requester.at("endpoint").get_ref<const std::string&>();
    const auto requirements =
        body.contains("requirements") ? body.at("requirements") : Json();
    naim::DelegationRequirements parsed;
    parsed.operation = operation;
    parsed.backend = requirements.is_object()
                         ? requirements.value("backend", std::string{})
                         : std::string{};
    parsed.platform = requirements.is_object()
                          ? requirements.value("platform", std::string{})
                          : std::string{};
    parsed.model = requirements.is_object()
                       ? requirements.value("model", std::string{})
                       : std::string{};
    parsed.memory_bytes =
        requirements.is_object()
            ? requirements.value("memory_bytes", std::int64_t{0})
            : std::int64_t{0};

    // Read telemetry before locking the journal. Both quotas and the new
    // reservation must use one critical section, even for simultaneous calls.
    auto states = source_->CurrentNodeStates(clock_());
    const auto view = gossip_->View();
    std::lock_guard lock(mutex_);
    if (!leader_->IsLocalLeader())
      return Reply(409, {{"error", "not_leader"},
                         {"leader", leader_->CurrentLeader().value_or("")}});
    if (OutstandingForRequesterLocked(fingerprint) >=
        policy_.max_proposals_per_requester)
      return Reply(429, {{"error", "requester_quota_exceeded"}});

    // PlanningChannel binds the requester endpoint to the authenticated peer.
    // Exclude it as well as the leader, so the next eligible peer can win.
    std::erase_if(states, [&](const naim::NodeState& state) {
      const auto& name = state.load.node_name;
      const auto peer = view.find(name);
      return peer == view.end() || peer->second.controller_url.empty() ||
             peer->second.controller_url == endpoint ||
             OutstandingForTargetLocked(name) >= policy_.max_outstanding_per_target;
    });
    const auto selection = naim::SelectDelegationTarget(
        states, leader_->ControllerName(), parsed);
    if (!selection.controller.has_value())
      return Reply(409, {{"error", "no_delegation_target"},
                         {"reason", selection.reason}});
    const auto found = view.find(*selection.controller);
    if (found == view.end())
      return Reply(409, {{"error", "target_unreachable"}});
    RecordProposalLocked(
        Proposal{fingerprint, *selection.controller, operation,
                 clock_() + policy_.proposal_ttl_ms});
    std::cerr << "delegation leader_proposal recorded requester="
              << fingerprint.substr(0, 16) << " target="
              << *selection.controller << " operation=" << operation << "\n";
    return Reply(200,
                 {{"controller_name", *selection.controller},
                  {"endpoint", found->second.controller_url},
                  {"reason", selection.reason}});
  }

  // network-pair: the target side. Confirm the leader's naming against the
  // leader's journal before checking the existing approval.
  if (leader_ == nullptr || !approve_)
    return Reply(503, {{"error", "leader_state_unavailable"}});
  const auto requester =
      body.contains("requester") ? body.at("requester") : Json::object();
  const auto identity =
      requester.contains("identity") ? requester.at("identity") : Json();
  const auto endpoint = requester.value("endpoint", std::string{});
  const auto operation = body.value("operation", std::string{});
  const auto fingerprint =
      identity.is_object() ? identity.value("fingerprint", std::string{})
                           : std::string{};
  if (!identity.is_object() || !IsFingerprint(fingerprint) ||
      endpoint.empty() || endpoint.size() > 2048 || !IsOperation(operation))
    return Reply(422, {{"error", "invalid_request"}});

  bool approved = false;
  {
    const auto name = leader_->CurrentLeader();
    if (name.has_value()) {
      if (*name == leader_->ControllerName()) {
        std::lock_guard lock(mutex_);
        approved = ProposalExistsLocked(fingerprint, *name, operation);
      } else if (gossip_ != nullptr) {
        const auto view = gossip_->View();
        const auto found = view.find(*name);
        if (found != view.end() && !found->second.controller_url.empty()) {
          try {
            const auto response = send_(
                found->second.controller_url, kLeaderConfirmPath,
                {{"requester_fingerprint", fingerprint},
                 {"controller_name", leader_->ControllerName()},
                 {"operation", operation}});
            approved = response.is_object() &&
                       response.value("approved", false);
          } catch (const std::exception&) {
            approved = false;  // leader unreachable: refuse the pairing
          }
        }
      }
    }
  }
  if (!approved) {
    std::cerr << "delegation network_pair rejected reason=not_confirmed "
              << "operation=" << operation << "\n";
    return Reply(403, {{"error", "leader_pairing_not_confirmed"}});
  }

  const Json receive_policy = {
      {"send_operations", Json::array()},
      {"receive_operations", Json::array({operation})},
      {"max_concurrent", policy_.pair_max_concurrent},
      {"max_duration_ms", policy_.pair_max_duration_ms}};
  try {
    approve_({{"identity", identity}, {"endpoint", endpoint},
              {"policy", receive_policy}});
  } catch (const std::exception&) {
    return Reply(409, {{"error", "approval_failed"}});
  }
  const Json send_policy = {
      {"send_operations", Json::array({operation})},
      {"receive_operations", Json::array()},
      {"max_concurrent", policy_.pair_max_concurrent},
      {"max_duration_ms", policy_.pair_max_duration_ms}};
  Json self_identity;
  if (self_identity_) {
    try {
      self_identity = self_identity_();
    } catch (const std::exception&) {
      self_identity = Json::object();
    }
  }
  std::cerr << "delegation network_pair approved requester="
            << fingerprint.substr(0, 16) << " operation=" << operation << "\n";
  return Reply(200,
               {{"identity", self_identity},
                {"endpoint", self_url_},
                {"policy", send_policy}});
}

std::size_t DelegationLeaderRouteHandler::OutstandingForRequesterLocked(
    const std::string& requester_fingerprint) const {
  const std::int64_t now = clock_();
  return std::count_if(proposals_.begin(), proposals_.end(),
                       [&](const Proposal& entry) {
                         return entry.expires_ms > now &&
                                entry.requester_fingerprint ==
                                    requester_fingerprint;
                       });
}

std::size_t DelegationLeaderRouteHandler::OutstandingForTargetLocked(
    const std::string& target_name) const {
  const std::int64_t now = clock_();
  return std::count_if(proposals_.begin(), proposals_.end(),
                       [&](const Proposal& entry) {
                         return entry.expires_ms > now &&
                                entry.target_name == target_name;
                       });
}

DelegationLeaderRouteHandler::Json
DelegationLeaderRouteHandler::LeaderStateSnapshot() const {
  std::lock_guard lock(mutex_);
  const std::int64_t now = clock_();
  Json outstanding = Json::object();
  std::size_t live = 0;
  for (const auto& entry : proposals_) {
    if (entry.expires_ms <= now)
      continue;
    ++live;
    outstanding[entry.target_name] =
        outstanding.value(entry.target_name, 0) + 1;
  }
  Json out;
  if (leader_ != nullptr) {
    out["leader"] = leader_->CurrentLeader().value_or("");
    out["is_local_leader"] = leader_->IsLocalLeader();
  }
  out["journal_entries"] = live;
  out["outstanding_per_target"] = outstanding;
  out["proposal_ttl_ms"] = policy_.proposal_ttl_ms;
  out["max_proposals_per_requester"] = policy_.max_proposals_per_requester;
  out["max_outstanding_per_target"] = policy_.max_outstanding_per_target;
  return out;
}

}  // namespace naim::controller
