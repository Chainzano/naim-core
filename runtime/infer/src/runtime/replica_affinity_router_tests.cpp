#include "runtime/replica_affinity_router.h"

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string Chat(const std::vector<std::string>& texts) {
  nlohmann::json messages = nlohmann::json::array();
  messages.push_back({{"role", "system"}, {"content", "shared rules"}});
  for (const auto& text : texts) {
    messages.push_back({{"role", "user"}, {"content", text}});
  }
  return nlohmann::json{{"messages", messages},
                        {"tools", nlohmann::json::array()},
                        {"max_tokens", 100}}
      .dump();
}

void ConversationStaysOnItsReplica() {
  naim::infer::ReplicaAffinityRouter router;
  const std::vector<std::string> replicas{"http://a:1", "http://b:2"};
  const auto first = router.Acquire(replicas, Chat({"one"}));
  router.Release(first);
  for (int turn = 0; turn < 6; ++turn) {
    const auto next =
        router.Acquire(replicas, Chat({"one", "answer", std::to_string(turn)}));
    router.Release(next);
    Expect(next == first, "the next turn must use the replica of its prefix");
  }
  std::cout << "ok: replica-affinity-conversation\n";
}

void NewRequestsGoToTheFreeReplica() {
  naim::infer::ReplicaAffinityRouter router;
  const std::vector<std::string> replicas{"http://a:1", "http://b:2"};
  const auto busy = router.Acquire(replicas, "{}");
  const auto other = router.Acquire(replicas, "{}");
  Expect(busy != other, "a new request must go to the replica with no open request");
  router.Release(busy);
  router.Release(other);
  std::cout << "ok: replica-affinity-least-open\n";
}

void BusyReplicaGivesWayAndGoneReplicaIsSkipped() {
  naim::infer::ReplicaAffinityRouter router;
  const std::vector<std::string> replicas{"http://a:1", "http://b:2"};
  const auto home = router.Acquire(replicas, Chat({"long"}));
  for (int i = 1; i < naim::infer::ReplicaAffinityRouter::kBusyRequests; ++i) {
    Expect(router.Acquire(replicas, Chat({"long", std::to_string(i)})) == home,
           "the replica of the prefix takes requests until it is busy");
  }
  Expect(router.Acquire(replicas, Chat({"long", "more"})) != home,
         "a busy replica gives a request to a free replica");
  const std::vector<std::string> only_other{
      home == replicas[0] ? replicas[1] : replicas[0]};
  Expect(router.Acquire(only_other, Chat({"long", "x"})) == only_other[0],
         "a replica that is not routable is not chosen");
  Expect(router.PrefixHashes("not json").empty(),
         "a body that is not a chat request has no prefix");
  std::cout << "ok: replica-affinity-busy-and-gone\n";
}

void RecordStaysBounded() {
  naim::infer::ReplicaAffinityRouter router(8);
  const std::vector<std::string> replicas{"http://a:1", "http://b:2"};
  for (int i = 0; i < 200; ++i) {
    router.Release(router.Acquire(replicas, Chat({std::to_string(i)})));
  }
  const auto home = router.Acquire(replicas, Chat({"199"}));
  router.Release(home);
  Expect(router.Acquire(replicas, Chat({"199", "next"})) == home,
         "recent records stay after old records go");
  std::cout << "ok: replica-affinity-bounded\n";
}

}  // namespace

int replica_affinity_router_tests() {
  ConversationStaysOnItsReplica();
  NewRequestsGoToTheFreeReplica();
  BusyReplicaGivesWayAndGoneReplicaIsSkipped();
  RecordStaysBounded();
  return 0;
}
