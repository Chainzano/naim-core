#include "naim/runtime/infer/runtime/replica_affinity_router.h"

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

// gpu01, 2026-12-14: replica a (CUDA) 1,932 and replica b (Vulkan) 778
// prompt tokens per second, 3.5 request bytes per token.
void Measure(naim::infer::ReplicaAffinityRouter& router) {
  naim::infer::ReplicaAffinityRouter::PromptTiming fast;
  fast.prompt_tokens = 22282;
  fast.prompt_ms = 11532;
  fast.predicted_ms = 3000;
  router.Observe("http://a:1", 77987, fast);
  naim::infer::ReplicaAffinityRouter::PromptTiming slow;
  slow.prompt_tokens = 47611;
  slow.prompt_ms = 61175;
  slow.predicted_ms = 3000;
  router.Observe("http://b:2", 166638, slow);
}

void ColdConversationGoesToTheFastFreeReplica() {
  const std::vector<std::string> replicas{"http://a:1", "http://b:2"};
  const std::string text(47000 * 3, 'w');
  for (int start = 0; start < 2; ++start) {
    naim::infer::ReplicaAffinityRouter router;
    Measure(router);
    // Without cost the replicas are taken in turn; with cost both turns
    // give the fast replica.
    if (start == 1) {
      router.Release(router.Acquire({replicas[1]}, "{}"));
    }
    const auto chosen = router.Acquire(replicas, Chat({text}));
    Expect(chosen == replicas[0],
           "a new 47k-token conversation must go to the fast free replica");
    router.Release(chosen);
  }
  std::cout << "ok: replica-cost-cold\n";
}

void WarmPrefixStaysOnTheSlowReplica() {
  naim::infer::ReplicaAffinityRouter router;
  Measure(router);
  const std::string text(47000 * 3, 'w');
  const auto home = router.Acquire({"http://b:2"}, Chat({text}));
  router.Release(home);
  const auto next = router.Acquire({"http://a:1", "http://b:2"},
                                   Chat({text, "short answer", "next"}));
  router.Release(next);
  Expect(next == "http://b:2",
         "a turn with a long cached prefix must stay on its replica");
  std::cout << "ok: replica-cost-warm\n";
}

void BusyFastReplicaGivesWay() {
  naim::infer::ReplicaAffinityRouter router;
  Measure(router);
  for (int i = 0; i < 6; ++i) {
    router.Acquire({"http://a:1"}, Chat({"other " + std::to_string(i)}));
  }
  const auto chosen =
      router.Acquire({"http://a:1", "http://b:2"}, Chat({"small question"}));
  Expect(chosen == "http://b:2",
         "a small request must not wait behind six requests");
  std::cout << "ok: replica-cost-queue\n";
}

void TimingsAreRead() {
  const auto timing = naim::infer::ReplicaAffinityRouter::ParseTimings(
      R"({"cache_n":21,"prompt_n":4,"prompt_ms":60.9,"predicted_ms":31.9})");
  Expect(timing && timing->prompt_tokens == 4 && timing->cached_tokens == 21 &&
             timing->prompt_ms > 60 && timing->predicted_ms > 31,
         "llama-server timings must be read");
  Expect(!naim::infer::ReplicaAffinityRouter::ParseTimings(R"({"prompt_n":4})"),
         "timings without prompt_ms must be refused");
  std::cout << "ok: replica-cost-timings\n";
}

}  // namespace

int replica_affinity_router_tests() {
  ConversationStaysOnItsReplica();
  NewRequestsGoToTheFreeReplica();
  BusyReplicaGivesWayAndGoneReplicaIsSkipped();
  RecordStaysBounded();
  ColdConversationGoesToTheFastFreeReplica();
  WarmPrefixStaysOnTheSlowReplica();
  BusyFastReplicaGivesWay();
  TimingsAreRead();
  return 0;
}
