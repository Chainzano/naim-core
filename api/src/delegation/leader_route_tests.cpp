#include "naim/api/delegation/leader_route.h"
#include "naim/api/http/routed_request.h"

#include "naim/planning/controller_gossip.h"
#include "naim/state/sqlite_store.h"

#include <cstddef>
#include <filesystem>
#include <future>
#include <iostream>
#include <latch>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

using naim::HttpRequest;
using naim::controller::RoutedRequest;

namespace {

using Json = nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string Fp(char value) { return std::string(64, value); }

// A fresh db path: the file is removed BEFORE any store opens it (deleting an
// already-opened database file would surface as sqlite disk I/O errors).
std::filesystem::path PrepareDb(const std::string& controller_name) {
  const auto path = std::filesystem::temp_directory_path() /
                    ("naim-leader-route-" + controller_name + ".db");
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return path;
}

// Fixed test clock: the gossiped loads are stamped with it, so the freshness
// classification sees them as fresh.
constexpr std::int64_t kNow = 1000000;

naim::NodeState MakeState(const std::string& name, double load, int gpu_count,
                          int direct) {
  naim::NodeState state;
  state.load.node_name = name;
  state.load.cpu = load;
  state.load.gpu = 0.0;
  state.load.disk = load;
  state.load.min = load;
  state.load.max = load;
  state.load.observed_at_ms = kNow;
  state.availability = naim::NodeSelectionAvailability::kAvailable;
  state.controller_name = name;
  state.gpu_count = gpu_count;
  state.direct_connections = direct;
  return state;
}

naim::GossipView MakeSeed() {
  naim::GossipView view;
  const auto add = [&](const std::string& name, const std::string& url,
                       double load, int gpu_count, int direct) {
    naim::GossipControllerState state;
    state.node_name = name;
    state.controller_url = url;
    state.load.node_name = name;
    state.load.cpu = load;
    state.load.gpu = 0.0;
    state.load.disk = load;
    state.load.min = load;
    state.load.max = load;
    state.load.observed_at_ms = kNow;
    state.version = 1;
    state.gpu_count = gpu_count;
    state.direct_connections = direct;
    view[name] = state;
  };
  // leader-a is the best-connected controller (the leader); target-b is the
  // only GPU controller; target-c is the freest CPU controller.
  add("leader-a", "http://leader-a", 0.2, 0, 3);
  add("target-b", "http://target-b", 0.9, 4, 1);
  add("target-c", "http://target-c", 0.3, 0, 1);
  return view;
}

naim::NetworkSnapshot MakeSnapshot() {
  naim::NetworkSnapshot snapshot;
  snapshot.captured_at_ms = kNow;
  snapshot.controller_name = "leader-a";
  snapshot.nodes["leader-a"] = MakeState("leader-a", 0.2, 0, 3);
  snapshot.nodes["target-b"] = MakeState("target-b", 0.9, 4, 1);
  snapshot.nodes["target-c"] = MakeState("target-c", 0.3, 0, 1);
  return snapshot;
}

// One controller process: store + gossip view + snapshot source + leader
// state + the route handler, with a fake peer transport and captured
// approvals. The leader pointer is attached after construction (the handler
// is built in the member-init list, before `leader` itself exists).
struct Harness {
  std::filesystem::path db;
  naim::ControllerStore store;
  naim::controller::GossipService gossip;
  naim::controller::GossipNetworkSnapshotSource source;
  naim::controller::NetworkLeaderState leader;
  naim::controller::DelegationLeaderRouteHandler handler;
  std::map<std::string, Json> routes;
  std::vector<Json> sent;
  std::vector<Json> approvals;
  std::string identity_fp;
  std::string name;

  explicit Harness(std::string controller_name, char identity_value,
                   naim::LeaderPairingPolicyConfig policy =
                       naim::LeaderPairingPolicyConfig{})
      : db(PrepareDb(controller_name)),
        store(db.string()),
        gossip(controller_name, "http://" + controller_name,
               [](const std::string&, const Json&) { return Json::object(); },
               []() { return naim::NodeState{}; }, 1000, 1, MakeSeed()),
        source(store, controller_name, gossip),
        leader(controller_name),
        handler(nullptr, &gossip, &source, "http://" + controller_name,
                [this](const std::string& url, const std::string& path,
                       const Json& body) {
                  sent.push_back({{"url", url}, {"path", path},
                                  {"body", body}});
                  const auto found = routes.find(url + "|" + path);
                  if (found == routes.end())
                    throw std::runtime_error("no route for " + url + path);
                  return found->second;
                },
                [this]() {
                  return Json{{"protocol", "naim-task-delegation-v1"},
                              {"public_key_base64",
                               std::string(43, 'A') + "="},
                              {"fingerprint", identity_fp}};
                },
                [this](const Json& approval) { approvals.push_back(approval); },
        std::move(policy)),
        identity_fp(Fp(identity_value)),
        name(std::move(controller_name)) {
    store.Initialize();
    leader.Reconcile(store, MakeSnapshot());
    handler.SetClock([]() { return kNow; });
    handler.SetLeader(&leader);
  }
  ~Harness() { std::filesystem::remove(db); }

  Json Post(const std::string& path, const Json& body) {
    HttpRequest request;
    request.method = "POST";
    request.path = path;
    request.body = body.dump();
    request.headers["content-type"] = "application/json";
    const auto response = handler.TryHandle(db.string(), "", RoutedRequest(request));
    Expect(response.has_value(), "the route handled the request");
    return Json::parse(response->body);
  }
  int Status(const std::string& path, const Json& body) {
    HttpRequest request;
    request.method = "POST";
    request.path = path;
    request.body = body.dump();
    request.headers["content-type"] = "application/json";
    const auto response = handler.TryHandle(db.string(), "", RoutedRequest(request));
    Expect(response.has_value(), "the route handled the request");
    return response->status_code;
  }
  std::pair<int, Json> Get(const std::string& path) {
    HttpRequest request;
    request.method = "GET";
    request.path = path;
    const auto response = handler.TryHandle(db.string(), "", RoutedRequest(request));
    Expect(response.has_value(), "the route handled the GET");
    return {response->status_code, Json::parse(response->body)};
  }
};

Json TargetRequest(const std::string& operation, const std::string& backend,
                   char requester = 'a') {
  return {{"operation", operation},
          {"requirements", {{"backend", backend}}},
          {"requester",
           {{"identity",
             {{"protocol", "naim-task-delegation-v1"},
              {"public_key_base64", std::string(43, 'A') + "="},
              {"fingerprint", Fp(requester)}}},
            {"endpoint", "http://follower-x"}}}};
}

}  // namespace

namespace {

constexpr auto kTargetPath = "/api/v1/leader/target";
constexpr auto kConfirmPath = "/api/v1/leader/confirm";
constexpr auto kPairPath = "/api/v1/leader/pair";

Json PairRequest() {
  Json identity = {{"protocol", "naim-task-delegation-v1"},
                   {"public_key_base64", std::string(43, 'A') + "="},
                   {"fingerprint", Fp('a')}};
  return {{"requester", {{"identity", std::move(identity)},
                         {"endpoint", "http://follower-x"}}},
          {"operation", "llm.generate"}};
}

// A non-leader refuses the target query.
void TestNotLeaderRefuses() {
  Harness harness("follower-x", 'a');
  Expect(harness.Status(kTargetPath, TargetRequest("llm.generate", "cuda")) ==
             409,
         "a non-leader refuses the target query");
  std::cout << "ok: leader-route-not-leader\n";
}

// The leader picks the most free hardware-compatible controller.
void TestLeaderSelectsTarget() {
  Harness harness("leader-a", 'a');
  const auto gpu =
      harness.Post(kTargetPath, TargetRequest("llm.generate", "cuda"));
  Expect(gpu.value("controller_name", std::string{}) == "target-b",
         "a cuda task lands on the only GPU controller");
  Expect(gpu.value("endpoint", std::string{}) == "http://target-b",
         "the target endpoint is returned");
  const auto cpu =
      harness.Post(kTargetPath, TargetRequest("worker.run", "cpu"));
  Expect(cpu.value("controller_name", std::string{}) == "target-c",
         "a cpu task lands on the freest controller");
  std::cout << "ok: leader-route-target-selection\n";
}

void TestRequesterIsNotItsOwnCpuTarget() {
  Harness harness("leader-a", 'a');
  auto request = TargetRequest("worker.run", "cpu", 'c');
  request["requester"]["endpoint"] = "http://target-c";
  const auto target = harness.Post(kTargetPath, request);
  Expect(target.value("controller_name", std::string{}) == "target-b" &&
             target.value("endpoint", std::string{}) == "http://target-b",
         "a CPU request from target-c must go to the next eligible controller");
  std::cout << "ok: leader-route-excludes-requester\n";
}

// The leader's proposal journal answers the target's confirmation.
void TestConfirmJournal() {
  Harness harness("leader-a", 'a');
  harness.Post(kTargetPath, TargetRequest("llm.generate", "cuda"));
  const auto yes = harness.Post(
      kConfirmPath,
      {{"requester_fingerprint", Fp('a')},
       {"controller_name", "target-b"},
       {"operation", "llm.generate"}});
  Expect(yes.value("approved", false), "the named pairing is confirmed");
  const auto wrong_op =
      harness.Post(
          kConfirmPath,
          {{"requester_fingerprint", Fp('a')},
           {"controller_name", "target-b"},
           {"operation", "worker.run"}});
  Expect(!wrong_op.value("approved", true), "an unproposed operation is refused");
  const auto wrong_target =
      harness.Post(
          kConfirmPath,
          {{"requester_fingerprint", Fp('a')},
           {"controller_name", "target-c"},
           {"operation", "llm.generate"}});
  Expect(!wrong_target.value("approved", true),
         "an unproposed target is refused");
  const auto stranger =
      harness.Post(
          kConfirmPath,
          {{"requester_fingerprint", Fp('c')},
           {"controller_name", "target-b"},
           {"operation", "llm.generate"}});
  Expect(!stranger.value("approved", true), "an unnamed requester is refused");
  std::cout << "ok: leader-route-confirm-journal\n";
}

// The target approves the requester once the leader's naming is confirmed.
void TestNetworkPairApproves() {
  Harness harness("target-b", 'b');
  harness.routes["http://leader-a|/api/v1/leader/confirm"] = {
      {"approved", true}};
  const auto pair = harness.Post(kPairPath, PairRequest());
  Expect(pair.value("endpoint", std::string{}) == "http://target-b",
         "the target returns its own endpoint");
  Expect(pair["identity"].value("fingerprint", std::string{}) == Fp('b'),
         "the target returns its own identity");
  Expect(pair["policy"]["send_operations"].size() == 1 &&
             pair["policy"]["send_operations"][0] == "llm.generate",
         "the send policy carries the operation");
  Expect(harness.approvals.size() == 1, "the requester was approved once");
  Expect(harness.approvals[0]["identity"].value("fingerprint",
                                                std::string{}) == Fp('a'),
         "the approved identity is the requester");
  Expect(harness.approvals[0]["endpoint"] == "http://follower-x",
         "the approved endpoint is the requester's");
  Expect(harness.approvals[0]["policy"]["receive_operations"][0] ==
             "llm.generate",
         "the receive policy carries the operation");
  std::cout << "ok: leader-route-network-pair-approves\n";
}

// Without the leader's confirmation the target refuses and approves nothing.
void TestNetworkPairRefused() {
  Harness harness("target-b", 'b');
  harness.routes["http://leader-a|/api/v1/leader/confirm"] = {
      {"approved", false}};
  Expect(harness.Status(kPairPath, PairRequest()) == 403,
         "an unconfirmed pairing is refused");
  Expect(harness.approvals.empty(), "nothing was approved");
  std::cout << "ok: leader-route-network-pair-refused\n";
}

// One requester cannot flood the journal: after kMaxProposalsPerRequester
// live proposals the leader answers 429 instead of recording more.
void TestRequesterQuota() {
  Harness harness("leader-a", 'a');
  for (int i = 0; i < 8; ++i) {
    const auto status = harness.Status(
        kTargetPath,
        TargetRequest("op" + std::to_string(i), "cuda", 'a'));
    Expect(status == 200, "the first eight proposals are recorded");
  }
  Expect(harness.Status(kTargetPath, TargetRequest("op8", "cuda", 'a')) == 429,
         "the ninth proposal from one requester is refused with 429");
  std::cout << "ok: leader-route-requester-quota\n";
}

// Soft reservation: a target carrying kMaxOutstandingPerTarget live proposals
// is skipped, so a concurrent proposal cannot pile onto the same controller.
void TestTargetReservation() {
  Harness harness("leader-a", 'a');
  // Fingerprints must be hex: 'a'-'f' then '0','1'.
  const std::vector<char> requesters = {'a', 'b', 'c', 'd', 'e', 'f', '0', '1'};
  for (const char requester : requesters) {
    const int status = harness.Status(
        kTargetPath,
        TargetRequest("op" + std::string(1, requester), "cpu", requester));
    Expect(status == 200,
           "the cpu proposals are recorded requester=" +
               std::string(1, requester) + " status=" + std::to_string(status));
  }
  // target-c is the freest cpu controller and is now fully reserved: the
  // reservation skips it and the proposal lands on the next-best target.
  const auto next = harness.Post(kTargetPath, TargetRequest("op2", "cpu", '2'));
  Expect(next.value("controller_name", std::string{}) == "target-b",
         "a reserved target is skipped in favour of the next-best controller");
  std::cout << "ok: leader-route-target-reservation\n";
}

void TestConcurrentProposalLimits() {
  naim::LeaderPairingPolicyConfig policy;
  policy.max_outstanding_per_target = 1;
  policy.max_proposals_per_requester = 1;
  const auto check_burst = [&](const std::string& backend,
                               const std::string& requesters, int refused_status) {
    Harness harness("leader-a", 'a', policy);
    std::latch ready(static_cast<std::ptrdiff_t>(requesters.size()));
    std::promise<void> start;
    const auto release = start.get_future().share();
    std::vector<std::future<int>> replies;
    replies.reserve(requesters.size());
    for (std::size_t index = 0; index < requesters.size(); ++index) {
      auto body = TargetRequest("op" + std::to_string(index), backend, requesters[index]);
      replies.push_back(std::async(std::launch::async, [&, body = std::move(body)] {
        ready.count_down();
        release.wait();
        return harness.Status(kTargetPath, body);
      }));
    }
    ready.wait();
    start.set_value();
    int accepted = 0;
    for (auto& reply : replies) {
      const auto status = reply.get();
      Expect(status == 200 || status == refused_status,
             "proposal must succeed or return its expected limit status");
      if (status == 200) ++accepted;
    }
    Expect(accepted == 1, "the concurrent burst must record exactly one proposal");
    const auto state = harness.Get("/api/v1/leader/state");
    Expect(state.first == 200 && state.second.value("journal_entries", 0) == 1,
           "the journal must contain exactly one entry after the burst");
    if (backend == "cuda") {
      Expect(state.second.at("outstanding_per_target").value("target-b", 0) == 1,
             "the only CUDA controller must have one reservation");
    }
  };

  // Different requesters contend for the only CUDA target. One requester
  // contends for its own quota when multiple CPU targets are available.
  check_burst("cuda", "abcdef01", 409);
  check_burst("cpu", "aaaaaaaa", 429);
  std::cout << "ok: leader-route-concurrent-proposal-limits\n";
}

// Fencing: a deposed leader must not confirm from its stale journal.
void TestDeposedLeaderConfirmRefused() {
  Harness harness("leader-a", 'a');
  harness.Post(kTargetPath, TargetRequest("llm.generate", "cuda"));
  // Re-elect from a snapshot where target-b is the best connected: leader-a
  // loses the election while its journal still holds the proposal.
  auto snapshot = MakeSnapshot();
  snapshot.nodes["leader-a"].direct_connections = 0;
  snapshot.nodes["target-b"].direct_connections = 5;
  harness.leader.Reconcile(harness.store, snapshot);
  const auto response = harness.Get(kConfirmPath);
  Expect(response.first == 405, "confirm is POST-only");
  const auto refused = harness.Post(
      kConfirmPath,
      {{"requester_fingerprint", Fp('a')},
       {"controller_name", "target-b"},
       {"operation", "llm.generate"}});
  Expect(refused.value("error", std::string{}) == "not_leader",
         "a deposed leader refuses to confirm");
  std::cout << "ok: leader-route-deposed-confirm\n";
}

// Operator inspection: leader identity + journal aggregates, no fingerprints.
void TestLeaderStateInspection() {
  Harness harness("leader-a", 'a');
  harness.Post(kTargetPath, TargetRequest("llm.generate", "cuda"));
  const auto response = harness.Get("/api/v1/leader/state");
  Expect(response.first == 200, "the inspection route answers GET");
  const auto& body = response.second;
  Expect(body.value("leader", std::string{}) == "leader-a",
         "the current leader is reported");
  Expect(body.value("is_local_leader", false),
         "the local leadership flag is reported");
  Expect(body.value("journal_entries", 0) == 1, "the journal size is reported");
  Expect(body["outstanding_per_target"].value("target-b", 0) == 1,
         "per-target outstanding counts are reported");
  Expect(body.dump().find(Fp('a')) == std::string::npos,
         "no requester fingerprint leaks through the inspection route");
  std::cout << "ok: leader-route-state-inspection\n";
}

// The journal budgets and pairing policy are input parameters: a configured
// quota replaces the compile-time default end to end.
void TestPolicyConfigurable() {
  naim::LeaderPairingPolicyConfig policy;
  policy.max_proposals_per_requester = 2;
  Harness harness("leader-a", 'a', policy);
  Expect(harness.Status(kTargetPath, TargetRequest("op0", "cuda", 'a')) == 200,
         "the first proposal is recorded under the configured quota");
  Expect(harness.Status(kTargetPath, TargetRequest("op1", "cuda", 'a')) == 200,
         "the second proposal is recorded under the configured quota");
  Expect(harness.Status(kTargetPath, TargetRequest("op2", "cuda", 'a')) == 429,
         "the configured per-requester quota replaces the default");
  const auto state = harness.Get("/api/v1/leader/state");
  Expect(state.second.value("max_proposals_per_requester", 0) == 2,
         "the inspection route reports the configured quota");
  std::cout << "ok: leader-route-policy-configurable\n";
}

}  // namespace

int leader_route_tests() {
  TestNotLeaderRefuses();
  TestLeaderSelectsTarget();
  TestRequesterIsNotItsOwnCpuTarget();
  TestConfirmJournal();
  TestNetworkPairApproves();
  TestNetworkPairRefused();
  TestRequesterQuota();
  TestTargetReservation();
  TestConcurrentProposalLimits();
  TestDeposedLeaderConfirmRefused();
  TestLeaderStateInspection();
  TestPolicyConfigurable();
  return 0;
}
