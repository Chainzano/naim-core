#include "naim/control/delegation/leader_pairing.h"

#include "naim/control/delegation/task_delegation.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using Json = nlohmann::json;
using naim::controller::LeaderPairing;
using naim::controller::TaskDelegation;
using naim::controller::TaskDelegationError;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}
template <typename Function>
void Refuses(const std::string& code, Function function) {
  try {
    function();
  } catch (const TaskDelegationError& error) {
    Expect(error.code() == code,
           "wrong refusal: " + error.code() + ", wanted " + code);
    return;
  }
  throw std::runtime_error("missing refusal: " + code);
}

// The leader query + pair handshake: a fake transport over a route table.
struct FakeTransport {
  std::map<std::string, Json> routes;
  std::vector<Json> sent;

  LeaderPairing::Send function() {
    return [this](const std::string& url, const std::string& path,
                  const Json& body) {
      sent.push_back({{"url", url}, {"path", path}, {"body", body}});
      const auto found = routes.find(url + "|" + path);
      if (found == routes.end())
        throw std::runtime_error("no route for " + url + path);
      return found->second;
    };
  }
};

Json DummyIdentity() {
  return {{"protocol", "naim-task-delegation-v1"},
          {"public_key_base64", std::string(43, 'A') + "="},
          {"fingerprint", std::string(64, 'a')}};
}

// The happy path: the leader names a target, the target returns the approval
// payload, and the client hands back a usable approval.
void TestPairingHappyPath() {
  FakeTransport transport;
  transport.routes["http://leader|/api/v1/leader/target"] = {
      {"controller_name", "target-b"}, {"endpoint", "http://target-b"}};
  transport.routes["http://target-b|/api/v1/leader/pair"] = {
      {"identity", DummyIdentity()},
      {"endpoint", "http://target-b"},
      {"policy", Json::object()}};
  LeaderPairing pairing(transport.function(), DummyIdentity,
                        "http://follower");
  pairing.leader_endpoint = []() -> std::optional<std::string> {
    return std::string("http://leader");
  };
  const auto approval =
      pairing.PairForTask({{"operation", "llm.generate"}});
  Expect(approval.is_object() && approval.contains("identity") &&
             approval.at("endpoint") == "http://target-b",
         "the approval payload is returned");
  Expect(transport.sent.size() == 2, "leader query then pair handshake");
  Expect(transport.sent[0].at("path") == "/api/v1/leader/target" &&
             transport.sent[1].at("path") ==
                 "/api/v1/leader/pair",
         "the leader is asked first, then the target");
  std::cout << "ok: leader-pairing-happy-path\n";
}

// Unknown leader / no target / unreachable target / malformed pair response:
// every failure degrades to an empty approval (the caller falls back).
void TestPairingFailuresDegrade() {
  FakeTransport transport;
  LeaderPairing pairing(transport.function(), DummyIdentity,
                        "http://follower");
  pairing.leader_endpoint = []() -> std::optional<std::string> {
    return std::nullopt;
  };
  Expect(pairing.PairForTask({{"operation", "llm.generate"}}).empty(),
         "no known leader -> no pairing");

  pairing.leader_endpoint = []() -> std::optional<std::string> {
    return std::string("http://leader");
  };
  transport.routes["http://leader|/api/v1/leader/target"] =
      Json::object();
  Expect(pairing.PairForTask({{"operation", "llm.generate"}}).empty(),
         "leader names no target -> no pairing");

  transport.routes["http://leader|/api/v1/leader/target"] = {
      {"endpoint", "http://target-b"}};
  // No network-pair route registered: the pair handshake throws.
  Expect(pairing.PairForTask({{"operation", "llm.generate"}}).empty(),
         "unreachable target -> no pairing");

  transport.routes["http://target-b|/api/v1/leader/pair"] = {
      {"identity", DummyIdentity()}};  // malformed: no endpoint/policy
  Expect(pairing.PairForTask({{"operation", "llm.generate"}}).empty(),
         "malformed pair response -> no pairing");
  std::cout << "ok: leader-pairing-failures-degrade\n";
}

}  // namespace

// The full loop: a full local controller (empty adapter -> local Reserve has
// no capacity), a leader-proposed pairing resolver, and the target side
// already approving the requester (what the network-pair route does). The
// existing delegation mechanism (capabilities -> reserve -> execute) then
// runs unchanged and the task lands on the proposed peer.
struct LoopFixture {
  std::atomic<std::int64_t> now{1000000};
  std::atomic<int> calls{0};
  std::map<std::string, TaskDelegation*> network;
  std::unique_ptr<TaskDelegation> a;
  std::unique_ptr<TaskDelegation> b;

  TaskDelegation::Adapter EmptyAdapter() {
    return {[this](const std::string&) { return Json::array(); },
            [this](const Json&, const Json&,
                   const TaskDelegation::Cancelled&) {},
            [this](const Json&, const Json&, const TaskDelegation::Emit&,
                   const TaskDelegation::Cancelled&) {
              ++calls;
              return Json::object();
            },
            nullptr};
  }
  TaskDelegation::Adapter FullAdapter() {
    return {[this](const std::string& requested) {
              Json result = Json::array();
              if (requested.empty() || requested == "llm.generate")
                result.push_back({{"operation", "llm.generate"},
                                  {"runtime", "amd-runtime"},
                                  {"backend", "rocm"},
                                  {"available_memory_bytes", 8192},
                                  {"available_slots", 2},
                                  {"ready", true},
                                  {"prepare_allowed", true}});
              return result;
            },
            [this](const Json&, const Json&,
                   const TaskDelegation::Cancelled&) {},
            [this](const Json&, const Json&, const TaskDelegation::Emit&,
                   const TaskDelegation::Cancelled&) {
              ++calls;
              return Json::object();
            },
            nullptr};
  }

  LoopFixture() {
    const auto exchange = [this](const std::string& endpoint,
                                 const Json& message) {
      return network.at(endpoint)->Receive(message);
    };
    const auto clock = [this] { return now.load(); };
    a = std::make_unique<TaskDelegation>(":memory:", EmptyAdapter(), exchange,
                                         clock, nullptr);
    b = std::make_unique<TaskDelegation>(":memory:", FullAdapter(), exchange,
                                         clock, nullptr);
    network["a"] = a.get();
    network["b"] = b.get();
  }

  Json Task(const std::string& id) {
    return {{"id", id},
            {"operation", "llm.generate"},
            {"requirements", {{"backend", "rocm"}}},
            {"input", {{"prompt", "x"}}},
            {"deadline_ms", now.load() + 60000}};
  }
  Json Policy() {
    return {{"send_operations", Json::array({"llm.generate"})},
            {"receive_operations", Json::array({"llm.generate"})},
            {"max_concurrent", 2},
            {"max_duration_ms", 60000}};
  }
};

void TestSubmitDelegatesViaLeaderProposal() {
  LoopFixture fixture;
  const Json approval_b = {{"identity", fixture.b->Identity()},
                           {"endpoint", "b"},
                           {"policy", fixture.Policy()}};
  // Both controllers require prior administrator approval.
  fixture.a->Approve(approval_b);
  fixture.b->Approve({{"identity", fixture.a->Identity()},
                      {"endpoint", "a"},
                      {"policy", fixture.Policy()}});
  // The follower side: the leader resolver hands back the approval payload.
  fixture.a->SetLeaderPairingResolver(
      [&approval_b](const Json&) { return approval_b; });

  fixture.a->Submit("owner-1", 1, fixture.Task("t-1"));
  // The delegating journal records the last observed receipt (the peer is
  // named synchronously); the peer's execution is asynchronous — poll it.
  const auto listed = fixture.a->List("owner-1");
  Expect(listed.size() == 1, "the task is journaled");
  const auto& task = listed[0];
  Expect(task.at("peer") == fixture.b->Identity().at("fingerprint"),
         "the task was delegated to the leader-proposed peer");
  for (int i = 0; i < 200 && fixture.calls.load() == 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  Expect(fixture.calls.load() == 1, "the peer executed the task once");
  bool paired = false;
  for (const auto& peer : fixture.a->Peers())
    if (peer.at("approval").at("identity").at("fingerprint") ==
        fixture.b->Identity().at("fingerprint"))
      paired = true;
  Expect(paired, "the proposed endpoint was marked as a pair (Approve)");
  std::cout << "ok: leader-pairing-submit-delegates\n";
}

// Without a usable proposal (and without approved peers) the submit refuses
// with no_capacity and nothing executes: the resolver never fabricates a pair.
void TestProposalCannotGrantTrust() {
  LoopFixture fixture;
  const Json candidate = {{"identity", fixture.b->Identity()}, {"endpoint", "b"},
                          {"policy", fixture.Policy()}};
  fixture.a->SetLeaderPairingResolver([candidate](const Json&) { return candidate; });
  Refuses("no_capacity", [&] { fixture.a->Submit("owner", 1, fixture.Task("unknown")); });
  Expect(fixture.a->Peers().empty(), "a proposal must not register a new peer");
  fixture.a->Approve(candidate);
  const auto fingerprint = fixture.b->Identity().at("fingerprint").get<std::string>();
  fixture.a->Revoke(fingerprint);
  Refuses("no_capacity", [&] { fixture.a->Submit("owner", 1, fixture.Task("revoked")); });
  Expect(fixture.a->Peers().front().at("active") == false, "revocation must survive a proposal");
}

void TestSubmitFallsBackWithoutPairing() {
  LoopFixture fixture;
  fixture.a->SetLeaderPairingResolver([](const Json&) { return Json::object(); });
  Refuses("no_capacity",
          [&fixture] { fixture.a->Submit("owner-2", 1, fixture.Task("t-2")); });
  Expect(fixture.calls.load() == 0, "nothing executed without a pair");
  Expect(fixture.a->Peers().empty(), "no peer was paired");
  std::cout << "ok: leader-pairing-fallback\n";
}

int leader_pairing_tests() {
  TestProposalCannotGrantTrust();
  TestPairingHappyPath();
  TestPairingFailuresDegrade();
  TestSubmitDelegatesViaLeaderProposal();
  TestSubmitFallsBackWithoutPairing();
  return 0;
}
