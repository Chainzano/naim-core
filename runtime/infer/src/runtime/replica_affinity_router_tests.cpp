#include "naim/runtime/infer/runtime/replica_affinity_router.h"

#include "naim/runtime/infer/http/model_response_observation.h"
#include "naim/runtime/infer/runtime/llama_prompt_cache_policy.h"
#include "naim/security/crypto_utils.h"

#include <algorithm>
#include <atomic>
#include <future>
#include <iostream>
#include <set>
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

void SharedSystemPrefixSurvivesSuffixChanges() {
  naim::infer::ReplicaAffinityRouter router;
  const std::string prefix(9000, 's');
  const auto first = router.PrefixHashes(Chat({prefix + "one"}));
  const auto second = router.PrefixHashes(Chat({prefix + "two"}));
  Expect(first.size() > 2 && first.size() == second.size() &&
             first[first.size() - 2] == second[second.size() - 2] &&
             first.back() != second.back(), "keep the stable prefix only");
  auto changed = nlohmann::ordered_json::parse(Chat({prefix + "one"}));
  changed["chat_template_kwargs"] = {{"mode", "other"}};
  Expect(router.PrefixHashes(changed.dump()).front() != first.front(),
         "different template settings do not share routing hints");
  const auto home = router.Acquire({"b"}, Chat({prefix + "one"}));
  router.Release(home);
  Expect(router.Acquire({"a", "b"}, Chat({prefix + "two"})) == "b",
         "use the replica with the long common prefix");
}

void NewRequestsGoToTheFreeReplica() {
  naim::infer::ReplicaAffinityRouter router;
  const std::vector<std::string> replicas{"http://a:1", "http://b:2"};
  const std::string shared(16000, 's');
  const auto busy = router.Acquire(replicas, Chat({shared, "first question"}));
  const auto other = router.Acquire(replicas, Chat({shared, "independent question"}));
  Expect(busy != other, "a new request must go to the replica with no open request");
  router.Release(busy);
  router.Release(other);
  std::cout << "ok: replica-affinity-least-open\n";
}

void ShadowPreviewPreservesColdRotation() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const std::vector<std::string> workers{"http://a:1", "http://b:2"};
  const auto body = Chat({"cold request"});
  const auto preview = [&] {
    std::uint64_t ticket = 42;
    auto chosen = router.Acquire(workers, body, 1, &ticket, nullptr, false, false, nullptr, true);
    Expect(ticket == 0, "A shadow preview reserved a request");
    return chosen;
  };
  const auto first = preview();
  Expect(!first.empty() && preview() == first, "A shadow preview changed cold rotation");
  const auto actual = router.Acquire(workers, body, 1, nullptr, nullptr, false, false);
  Expect(actual == first, "The preview advanced the next real route");
  router.Release(actual, 0, false);
  Expect(preview() != first, "The real route did not advance rotation");
}

void BusyReplicaGivesWayAndGoneReplicaIsSkipped() {
  naim::infer::ReplicaAffinityRouter router;
  const std::vector<std::string> replicas{"http://a:1", "http://b:2"};
  const auto home = router.Acquire(replicas, Chat({"long"}));
  for (int i = 1; i < naim::infer::ReplicaAffinityRouter::kBusyRequests; ++i) {
    Expect(router.Acquire({home}, Chat({"long", std::to_string(i)})) == home,
           "the only eligible replica can take concurrent requests");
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

void FastReplicaCanWinWithWorkInFlight() {
  const std::vector<std::string> replicas{"http://a:1", "http://b:2"};
  naim::infer::ReplicaAffinityRouter router;
  Measure(router);
  const auto first = router.Acquire(replicas, Chat({std::string(141000, 'a')}));
  Expect(first == replicas[0], "the first cold request picks the fast replica");
  const auto next = router.Acquire(replicas, Chat({std::string(141000, 'b')}));
  Expect(next == replicas[0],
         "the fast replica can finish both jobs before the slower idle replica");
  router.Release(first);
  router.Release(next);
}

void WarmContinuationUsesSpareSlotWhenAllReplicasAreBusy() {
  const std::vector<std::string> replicas{"http://a:1", "http://b:2"};
  for (int slots : {1, 2}) {
    naim::infer::ReplicaAffinityRouter router;
    Measure(router);
    const std::string prefix(24000, 't');
    router.Release(router.Acquire({replicas[1]}, Chat({prefix}), slots));
    router.Acquire({replicas[0]}, Chat({"running on a"}), slots);
    router.Acquire({replicas[1]}, Chat({std::string(32000, 'l')}), slots);
    const auto next = router.Acquire(replicas, Chat({prefix, "receipt"}), slots);
    Expect(next == replicas[slots == 2 ? 1 : 0],
           "spare capacity can preserve a warm prefix without delaying a full replica");
  }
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

void DecodeBreaksWarmReplicaTie() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const std::vector<std::string> replicas{"a", "b"};
  const auto prompt = Chat({std::string(4000, 'p')});
  for (const auto& replica : replicas) {
    router.Release(router.Acquire({replica}, prompt));
    router.Observe(replica, 4000, Router::PromptTiming{
        .prompt_tokens = 1200, .prompt_ms = 1200,
        .predicted_ms = replica == "a" ? 300.0 : 1000.0, .predicted_tokens = 10});
    router.Observe(replica, 4000, Router::PromptTiming{
        .prompt_tokens = 60, .cached_tokens = 1140, .prompt_ms = 400,
        .predicted_ms = replica == "a" ? 300.0 : 1000.0, .predicted_tokens = 10});
  }
  Expect(router.Acquire({"b", "a"}, prompt) == "a",
         "two warm replicas retain their hints and the faster decoder wins");
}

void FailedLeaseDoesNotCreateAffinity() {
  naim::infer::ReplicaAffinityRouter router;
  const auto retained = Chat({"retained"});
  const auto failed = Chat({"failed"});
  std::uint64_t keep = 0;
  std::uint64_t discard = 0;
  router.Acquire({"a"}, retained, 2, &keep);
  router.Acquire({"a"}, failed, 2, &discard);
  router.Release("a", discard, false);
  router.Release("a", keep, true);
  router.Release(router.Acquire({"b"}, failed));
  Expect(router.Acquire({"a", "b"}, retained) == "a",
         "a failed response cannot update affinity or release a different request");
}

void AffinityUsesTheUserScope() {
  naim::infer::ReplicaAffinityRouter router;
  auto request = nlohmann::json::parse(Chat({"same text"}));
  request["__naim_kv_scope"] = "subject-one";
  const auto one = router.PrefixHashes(request.dump());
  request["__naim_kv_scope"] = "subject-two";
  const auto two = router.PrefixHashes(request.dump());
  Expect(one.size() == two.size() && one.front() != two.front(),
         "a different owner must not get a routing hint for these tokens");
}

void MeasuredLongRequestsSplitAndPreserveShortWarmTurn() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const std::vector<std::string> replicas{"http://a:1", "http://b:2"};
  Measure(router);
  const auto scoped = [](const std::string& data, char owner, char proof,
                        const std::string& suffix = "start") {
    auto req = nlohmann::json::parse(Chat({data, suffix}));
    req["__naim_kv_scope"] = std::string(64, owner);
    req["__naim_kv_proof"] = std::string(64, proof);
    return req.dump();
  };
  const std::string prompt(6000, 'p');
  std::uint64_t ticket = 0;
  const auto seed = router.Acquire({replicas[0]}, scoped(prompt, 'a', 'b'), 4,
                                   &ticket, nullptr, true);
  router.Observe(seed, 6000, {.prompt_tokens = 1710, .prompt_ms = 900,
                              .predicted_ms = 180, .predicted_tokens = 6}, 1080, ticket);
  router.Release(seed, ticket);
  auto first = router.Acquire(replicas, scoped(std::string(141000, 'x'), 'c', 'd'), 4,
                              nullptr, nullptr, true);
  auto second = router.Acquire(replicas, scoped(std::string(141000, 'y'), 'e', 'f'), 4,
                               nullptr, nullptr, true);
  Expect(first == replicas[0] && second == replicas[1],
         "two long independent requests must use both eligible engines");
  Router::RouteEstimate info;
  const auto next = router.Acquire(replicas, scoped(prompt, 'a', 'b', "next"), 4,
                                   nullptr, &info, true);
  Expect(next == seed && info.prefix_bytes >= prompt.size() && info.cost_ms.has_value(),
         "short continuation should keep valid affinity with spare slots on two busy workers");
  Expect(info.service_ms < 500,
         "short output uses output history for its requested limit");
  std::cout << "ok: replica-cost-long-split-warm-short\n";
}

void OnlyMatchingCacheRequestsUseSignedHints() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const std::string prompt(2000, 'p');
  auto request = nlohmann::json::parse(Chat({prompt + "first"}));
  request["__naim_kv_scope"] = std::string(64, 'a');
  request["__naim_kv_proof"] = std::string(64, 'b');
  router.Release(router.Acquire({"a"}, request.dump(), 2, nullptr, nullptr, true));

  request["messages"][1]["content"] = prompt + "second";
  Router::RouteEstimate info;
  router.Release(router.Acquire({"a"}, request.dump(), 2, nullptr, &info, true));
  Expect(info.prefix_bytes > 1500, "related short messages use intermediate prefix checkpoints");
  router.Release(router.Acquire({"a"}, request.dump(), 2, nullptr, &info, true, false));
  Expect(info.prefix_bytes == 0, "a disabled runtime cache has no routing affinity");
  request["cache_prompt"] = false;
  router.Release(router.Acquire({"a"}, request.dump(), 2, nullptr, &info, true));
  Expect(info.prefix_bytes == 0, "a disabled request cache has no routing affinity");
  request.erase("cache_prompt");
  request["__naim_kv_proof"] = std::string(64, 'c');
  router.Release(router.Acquire({"a"}, request.dump(), 2, nullptr, &info, true), 0, false);
  Expect(info.prefix_bytes == 0, "a different proof cannot find another request's hint");
  request["__naim_kv_proof"] = "invalid";
  for (int i = 0; i < 2; ++i) {
    router.Release(router.Acquire({"a"}, request.dump(), 2, nullptr, &info, true));
    Expect(info.prefix_bytes == 0, "malformed proofs cannot use or create affinity");
  }
  request.erase("__naim_kv_scope");
  request.erase("__naim_kv_proof");
  for (int i = 0; i < 2; ++i) {
    router.Release(router.Acquire({"a"}, request.dump(), 2, nullptr, &info, true));
    Expect(info.prefix_bytes == 0, "unscoped protected requests do not create affinity");
  }
  std::cout << "ok: replica-affinity-scoped-hints\n";
}

void OutputHistorySeparatesRequestLimits() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const auto body = [](int limit) {
    auto req = nlohmann::json::parse(Chat({std::string(3200, 'p')}));
    req["max_tokens"] = limit;
    return req.dump();
  };
  const auto observe_request = [&](int limit, int generated) {
    std::uint64_t ticket = 0;
    router.Acquire({"a"}, body(limit), 4, &ticket);
    router.Observe("a", 3200, {.prompt_tokens = 1000, .prompt_ms = 1000,
                               .predicted_ms = generated * 10.0,
                               .predicted_tokens = generated}, 0, ticket);
    router.Release("a", ticket);
  };
  observe_request(144, 6);
  observe_request(4096, 700);
  Router::RouteEstimate info;
  router.Release(router.Acquire({"a"}, body(144), 4, nullptr, &info));
  Expect(info.service_ms < 100, "long outputs must not inflate short output costs");
  router.Release(router.Acquire({"a"}, body(4096), 4, nullptr, &info));
  Expect(info.service_ms > 6000, "long output cost uses its own observed length");
  std::cout << "ok: replica-cost-output-limit-history\n";
}

void WarmSlotSurvivesWeakPrefixAndUnmeasuredPeer() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const std::string header(600, 'h');
  const std::string context(3400, 'c');
  const auto body = [&](const std::string& context, const std::string& tail) {
    auto req = nlohmann::json::parse(Chat({header + context, tail}));
    req["__naim_kv_scope"] = std::string(64, 'a');
    req["__naim_kv_proof"] = std::string(64, 'b');
    return req.dump();
  };
  std::uint64_t warm = 0;
  router.Acquire({"a"}, body(context, "first"), 4, &warm, nullptr, true);
  router.Observe("a", 4040, {.prompt_tokens = 1050, .prompt_ms = 1260,
                             .predicted_ms = 280, .predicted_tokens = 9}, 0, warm);
  router.Release("a", warm);
  Router::RouteEstimate info;
  std::uint64_t bulk = 0;
  router.Acquire({"a"}, body(std::string(44000, 'l'), "bulk"), 4, &bulk, &info, true);
  Expect(info.prefix_bytes == 0, "a shared system header must not take the warm slot");
  std::uint64_t ticket = 0;
  const auto next = router.Acquire({"a", "b"}, body(context, "next"), 4,
                                   &ticket, &info, true);
  Expect(next == "a" && info.prefix_bytes >= 4000,
         "keep a known warm slot when the cold replica is unmeasured");
  router.Release("a", ticket, false);
  router.Release("a", bulk, false);
  router.Acquire({"a"}, body(context, "retry"), 4, nullptr, &info, true);
  Expect(info.prefix_bytes == 0, "a failed replacement cannot restore the old hint");
  std::cout << "ok: replica-cost-calibration-and-slot-retirement\n";
}

void LiveWorkerStateOverridesHistory() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const auto body = Chat({std::string(3500, 'a')});
  router.Release(router.Acquire({"a"}, body, 4));
  Router::RouteEstimate info;
  Router::SlotStates live{{"a", {0, 0, 4, 4}}, {"b", {3, 1, 4, 3}}};
  const auto choose = [&] {
    auto target = router.Acquire({"a", "b"}, body, 4, nullptr, &info, false, true, &live);
    router.Release(target);
    return target;
  };
  Expect(choose() == "b" && info.prefix_bytes > 0, "confirmed warm slot beats stale history");
  live["b"] = {0, 2, 4, 0};
  Expect(choose() == "a" && info.prefix_bytes == 0, "an unavailable lane cannot claim a hit");
  live.clear();
  choose();
  Expect(info.prefix_bytes == 0, "probe failures cannot revive an earlier prediction");
}

void InteractiveColdTiesRequireAgreementAndSuccess() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const std::vector<std::string> workers{"a", "b"};
  const auto plain = Chat({"cold request"});
  auto scoped = nlohmann::json::parse(plain);
  scoped["__naim_kv_scope"] = std::string(64, 'a');
  scoped["__naim_kv_proof"] = std::string(64, 'b');
  const auto signed_body = scoped.dump();
  const Router::SlotState ready{0, 0, 2, 2, true, 1};
  Router::SlotStates live{{"a", ready}, {"b", ready}};
  const auto route = [&](const std::string& body, const Router::SlotStates& state, bool ok) {
    std::uint64_t ticket = 0;
    const auto selected = router.Acquire(workers, body, 2, &ticket, nullptr, true, true, &state);
    router.Release(selected, ticket, ok);
    return selected;
  };
  Expect(route(plain, live, false) == "a", "unscoped work uses the ordinary order");
  auto disagreement = live;
  disagreement.at("a").interactive = false;
  Expect(route(signed_body, disagreement, true) == "b", "worker disagreement uses the ordinary order");
  auto busy = live;
  busy.at("a").available = 0;
  busy.at("a").busy = 2;
  Expect(route(signed_body, busy, true) == "b", "an unavailable worker does not take this request");
  {
    auto background = live;
    for (auto& entry : background) entry.second.interactive = false;
    auto occupied = live;
    occupied.at("a").busy = 1;
    occupied.at("a").available = 1;
    std::uint64_t ticket = 0;
    router.Acquire({"a"}, signed_body, 2, &ticket, nullptr, true, true, &background);
    Expect(route(signed_body, occupied, false) == "a",
           "a verified background batch leaves room for interactive calibration");
    router.Release("a", ticket, false);
    router.Acquire({"a"}, signed_body, 2, &ticket, nullptr, true, true, &live);
    Expect(route(signed_body, occupied, false) == "b",
           "a concurrent interactive call still uses the less busy replica");
    router.Release("a", ticket, false);
  }
  Expect(route(signed_body, live, false) == "a", "background work must preserve the first interactive tie");
  Expect(route(signed_body, live, true) == "a", "a failed interactive call must preserve its tie");
  auto warm = live;
  warm.at("a").matched = 1;
  Expect(route(signed_body, warm, true) == "a", "a warm live prefix outranks a cold replica");
  Expect(route(signed_body, live, true) == "b", "only a completed cold tie rotates");
  Expect(route(signed_body, live, true) == "a", "successful cold ties rotate between eligible workers");
  {
    auto background = live;
    for (auto& entry : background) entry.second.interactive = false;
    auto occupied = live;
    occupied.at("a").busy = 1;
    occupied.at("a").available = 1;
    router.Observe("a", 4000, {1000, 0, 1000, 0.001, 1});
    std::uint64_t ticket = 0;
    router.Acquire({"a"}, signed_body, 2, &ticket, nullptr, true, true, &background);
    Expect(route(signed_body, occupied, false) == "a",
           "a free interactive slot with measured throughput beats an uncalibrated tie");
    router.Observe("b", 4000, {1000, 0, 2000, 0.001, 1});
    Expect(route(signed_body, occupied, false) == "a",
           "lower priority work need not finish before a short foreground turn");
    router.Release("a", ticket, false);
  }
  std::cout << "ok: replica-verified-interactive-cold-ties\n";
}

void LongBackgroundPrefillChangesInteractiveCost() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const auto scoped = [](const std::string& text) {
    auto request = nlohmann::json::parse(Chat({text}));
    request["__naim_kv_scope"] = std::string(64, 'a');
    request["__naim_kv_proof"] = std::string(64, 'b');
    return request.dump();
  };
  const auto foreground = scoped(std::string(1200, 'f'));
  const auto background = scoped(std::string(48000, 'b'));
  const std::vector<std::string> workers{"a", "b"};
  const Router::SlotState ready{0, 0, 4, 4, true, 2};
  Router::SlotStates live{{"a", ready}, {"b", ready}};
  Router::SlotStates background_probe{{"a", {0, 0, 4, 2, false, 2}}};
  router.Observe("a", 4000, {1000, 0, 1000, 1, 1});
  router.Observe("b", 4000, {1000, 0, 1500, 1, 1});
  Router::RouteEstimate info;
  const auto route = [&](const std::vector<std::string>& choices) {
    std::uint64_t ticket = 0;
    const auto target = router.Acquire(choices, foreground, 4, &ticket, &info,
                                       true, true, &live);
    router.Release(target, ticket, false);
    return target;
  };
  Expect(route(workers) == "a", "faster idle worker wins before contention");
  std::uint64_t running = 0;
  router.Acquire({"a"}, background, 4, &running, nullptr, true, true,
                 &background_probe);
  live.at("a").busy = 1;
  live.at("a").available = 3;
  std::uint64_t inspected_ticket = 0;
  const auto inspected = router.Acquire({"a"}, foreground, 4, &inspected_ticket,
                                         &info, true, true, &live);
  Expect(inspected == "a" && info.wait_ms > info.service_ms / 4,
         "a protected slot still pays for overlapping long prefill");
  router.Release("a", inspected_ticket, false);
  Expect(route(workers) == "b" && info.wait_ms == 0,
         "the slower idle worker can win while fast worker prefills");
  live.at("a").matched = router.PrefixHashes(foreground).size();
  Expect(route(workers) == "a" && info.prefix_bytes > 0,
         "a confirmed resident prefix can still outweigh the overlap");
  router.Release("a", running, false);
  std::cout << "ok: replica-interactive-prefill-contention\n";
}

void LongBackgroundPrefillsPreferAvailableCompute() {
  using Router = naim::infer::ReplicaAffinityRouter;
  const std::vector<std::string> workers{"a", "b"};
  auto request = nlohmann::json::parse(Chat({std::string(48000, 'b')}));
  request["__naim_kv_scope"] = std::string(64, 'a');
  request["__naim_kv_proof"] = std::string(64, 'b');
  const auto body = request.dump();
  const Router::SlotState ready{0, 0, 4, 2, false, 2};
  Router::SlotStates live{{"a", ready}, {"b", ready}};
  const auto choose = [&](double slow_prefill_ms) {
    Router router;
    for (const auto& worker : workers) {
      std::uint64_t sample = 0;
      router.Acquire({worker}, body, 4, &sample, nullptr, true, true, &live);
      router.Observe(worker, body.size(),
                     {12000, 0, worker == "a" ? 12000.0 : slow_prefill_ms, 1, 1},
                     0, sample);
      router.Release(worker, sample, false);
    }
    router.Observe("a", body.size(), {12000, 0, 4000, 1, 1});
    router.Acquire({"a"}, body, 4, nullptr, nullptr, true, true, &live);
    auto active = live;
    active.at("a").busy = 1;
    active.at("a").available = 1;
    Router::RouteEstimate info;
    const auto result = router.Acquire(workers, body, 4, nullptr, &info,
                                       true, true, &active);
    Expect(info.idle_cost_ms && *info.idle_cost_ms > 0,
           "trace the best idle calibrated cost");
    return result;
  };
  Expect(choose(40000) == "b", "spread comparable long prefills across available compute");
  Expect(choose(60000) == "a", "keep a faster busy worker if the idle worker costs too much");
  std::cout << "ok: replica-background-prefill-headroom\n";
}

std::string ScopedChat(const std::string& text) {
  auto request = nlohmann::json::parse(Chat({text}));
  request["__naim_kv_scope"] = std::string(64, 'a');
  request["__naim_kv_proof"] = std::string(64, 'b');
  return request.dump();
}

void StaleProbeCannotOverfillReplica() {
  using Router = naim::infer::ReplicaAffinityRouter;
  const auto turn = ScopedChat(std::string(4000, 'f'));
  Router::SlotStates live{{"a", {0, 0, 2, 2, true, 1}},
                          {"b", {0, 0, 2, 2, true, 1}}};
  Router router;
  router.Observe("a", 4000, {1000, 0, 1000, 1, 1});
  router.Observe("b", 4000, {1000, 0, 12000, 1, 1});
  std::uint64_t first = 0, second = 0, ticket = 0;
  router.Acquire({"a"}, turn, 2, &first, nullptr, true, true, &live);
  router.Acquire({"a"}, turn, 2, &second, nullptr, true, true, &live);
  live.at("a").matched = router.PrefixHashes(turn).size();
  live.at("a").busy = 1;
  live.at("a").available = 1;

  Router::RouteEstimate info;
  auto target = router.Acquire({"a", "b"}, turn, 2, &ticket, &info, true, true, &live);
  Expect(target == "b" && info.prefix_bytes == 0,
         "a stale warm probe cannot route past a newer slot grant");
  router.Release(target, ticket, false);
  router.Release("a", second, false);

  target = router.Acquire({"a", "b"}, turn, 2, &ticket, &info, true, true, &live);
  Expect(target == "a" && info.prefix_bytes > 0,
         "the warm slot may accept work after the newer grant is released");
  router.Release(target, ticket, false);
  router.Release("a", first, false);
  std::cout << "ok: replica-stale-probe-capacity\n";
}

void ColdPrefillsAccountForSharedCompute() {
  using Router = naim::infer::ReplicaAffinityRouter;
  const std::vector<std::string> workers{"a", "b"};
  for (const bool scoped : {false, true}) {
    const auto turn = scoped ? ScopedChat(std::string(8000, 'f'))
                             : Chat({std::string(8000, 'f')});
    const auto bulk = scoped ? ScopedChat(std::string(36000, 'b'))
                             : Chat({std::string(36000, 'b')});
    Router::SlotStates live;
    if (scoped) live = {{"a", {0, 0, 4, 4, true, 2}},
                        {"b", {0, 0, 4, 4, true, 2}}};
    Router router;
    router.Observe("a", 4000, {1000, 0, 1000, 1, 1});
    router.Observe("b", 4000, {1000, 0, 3500, 1, 1});
    std::uint64_t running = 0;
    router.Acquire({"a"}, bulk, 4, &running, nullptr, true, true, &live);

    const auto route = [&](const Router::SlotStates& probes) {
      std::uint64_t ticket = 0;
      const auto target = router.Acquire(workers, turn, 4, &ticket, nullptr, true, true, &probes);
      router.Release(target, ticket, false);
      return target;
    };
    Expect(route(live) == "b", "long cold prefills spread while a replica has outstanding work");
    if (scoped) {
      live.at("a").matched = router.PrefixHashes(turn).size();
      Expect(route(live) == "a", "a substantial confirmed warm prefix still saves compute");
      live.at("a").matched = 0;
    }
    router.Observe("b", 4000, {1000, 0, 14000, 1, 1});
    Expect(route(live) == "a", "a substantially faster replica can still win with work in flight");
    router.Release("a", running, false);
  }
  std::cout << "ok: replica-shared-prefill-compute\n";
}

void WarmInteractiveTrafficBootstrapsWithoutBackgroundDecode() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const auto foreground = ScopedChat(std::string(1200, 'f'));
  const auto background = ScopedChat(std::string(48000, 'b'));
  Router::SlotStates live{{"a", {1, 0, 4, 4, true, 2}}};
  Router::RouteEstimate info;
  std::uint64_t ticket = 0;
  router.Acquire({"a"}, foreground, 4, &ticket, &info, true, true, &live);
  Expect(!info.cost_ms, "empty router starts without a rate");
  router.Observe("a", foreground.size(), {115, 380, 210, 0, 0}, 214, ticket);
  router.Release("a", ticket, true);
  router.Acquire({"a"}, foreground, 4, &ticket, &info, true, true, &live);
  Expect(!info.cost_ms, "prefill-only response does not calibrate foreground work");
  router.Observe("a", foreground.size(), {115, 380, 210, 401, 11}, 615, ticket);
  router.Release("a", ticket, true);
  router.Acquire({"a"}, foreground, 4, &ticket, &info, true, true, &live);
  Expect(info.cost_ms && info.service_ms > 401 && info.service_ms < 1500,
         "small useful warm traffic establishes a provisional estimate");
  const auto foreground_cost = info.service_ms;
  router.Release("a", ticket, true);

  Router::SlotStates bulk{{"a", {0, 0, 4, 2, false, 2}}};
  router.Acquire({"a"}, background, 4, &ticket, &info, true, true, &bulk);
  Expect(!info.cost_ms, "a warm sample alone does not calibrate bulk prefill");
  router.Observe("a", background.size(), {10000, 0, 25000, 23000, 800}, 48000, ticket);
  router.Release("a", ticket, true);
  router.Acquire({"a"}, foreground, 4, &ticket, &info, true, true, &live);
  Expect(info.cost_ms && info.service_ms < foreground_cost * 1.5,
         "a long bulk answer cannot supply foreground generation length or time");
  router.Release("a", ticket, true);
  std::cout << "ok: replica-warm-interactive-bootstrap\n";
}

void ColdInteractiveAvoidsAnOutstandingLongPrefill() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const auto foreground = ScopedChat(std::string(1200, 'f'));
  const auto background = ScopedChat(std::string(48000, 'b'));
  Router::SlotStates bulk{{"a", {0, 0, 4, 2, false, 2}}};
  Router::SlotStates live{{"a", {1, 1, 4, 3, true, 2}},
                          {"b", {0, 0, 4, 4, true, 2}}};
  std::uint64_t running = 0, ticket = 0;
  Router::RouteEstimate info;
  router.Acquire({"a"}, background, 4, &running, nullptr, true, true, &bulk);
  auto target = router.Acquire({"a", "b"}, foreground, 4, &ticket, &info, true, true, &live);
  Expect(target == "b" && !info.cost_ms,
         "before calibration, give compute contention priority over a warm slot");
  router.Observe("b", foreground.size(), {480, 0, 500, 300, 11}, 805, ticket);
  router.Release("b", ticket, true);
  live.at("b").busy = 4;
  live.at("b").available = 0;
  target = router.Acquire({"a", "b"}, foreground, 4, &ticket, &info, true, true, &live);
  Expect(target == "a" && info.cost_ms && info.wait_ms > info.service_ms / 4,
         "new rates apply to a long prefill admitted before the first sample");
  router.Release("a", ticket, true);
  router.Release("a", running, true);
  std::cout << "ok: replica-cold-interactive-prefill-contention\n";
}

void InteractiveDecodeUsesLocalElapsedTime() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const auto request = ScopedChat(std::string(1200, 'f'));
  Router::SlotStates live{{"a", {0, 0, 4, 4, true, 2}},
                          {"b", {0, 0, 4, 4, true, 2}}};
  for (const auto* worker : {"a", "b"}) {
    const bool fast = std::string_view(worker) == "a";
    std::uint64_t ticket = 0;
    router.Acquire({worker}, request, 4, &ticket, nullptr, true, true, &live);
    router.Observe(worker, request.size(),
                   {400, 0, 200, fast ? 400.0 : 800.0, fast ? 6 : 36}, 0, ticket);
    router.Release(worker, ticket, true);
  }
  Router::RouteEstimate info;
  const auto target = router.Acquire({"b", "a"}, request, 4, nullptr, &info,
                                     true, true, &live);
  Expect(target == "a" && info.service_ms < 610,
         "another replica's longer output cannot inflate a measured decode");
  std::cout << "ok: replica-local-interactive-decode\n";
}

void ResponsivePrefillLearnsFromVerifiedOverlap() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const auto foreground = ScopedChat(std::string(1200, 'f'));
  const auto background = ScopedChat(std::string(48000, 'b'));
  Router::SlotStates live{{"a", {0, 1, 4, 3, true, 2}}};
  Router::SlotStates bulk{{"a", {0, 0, 4, 2, false, 2}}};
  router.Observe("a", 4000, {1000, 0, 1000, 300, 10});
  std::uint64_t running = 0;
  router.Acquire({"a"}, background, 4, &running, nullptr, true, true, &bulk);
  Router::RouteEstimate info;
  std::uint64_t ticket = 0;
  router.Acquire({"a"}, foreground, 4, &ticket, &info, true, true, &live);
  Expect(info.wait_ms == info.service_ms, "first overlap stays conservative");
  router.Observe("a", foreground.size(), {300, 0, 300, 300, 10}, 610, ticket);
  router.Release("a", ticket, true);
  router.Acquire({"a"}, foreground, 4, &ticket, &info, true, true, &live);
  Expect(info.wait_ms < info.service_ms && info.wait_ms >= info.service_ms / 4,
         "measured overlap can reduce the penalty but cannot remove its lane cost");
  router.Release("a", ticket, false);
  router.Release("a", running, false);
  std::cout << "ok: replica-measured-protected-overlap\n";
}

void BulkSampleDuringStartupDoesNotCalibrateForeground() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const auto turn = ScopedChat(std::string(1200, 'f'));
  const auto bulk = ScopedChat(std::string(48000, 'b'));
  Router::SlotStates live{{"a", {0, 0, 4, 4, true, 2}},
                          {"b", {2, 1, 4, 3, true, 2}}};
  Router::SlotStates slots{{"b", {0, 0, 4, 2, false, 2}}};
  std::uint64_t ticket = 0;
  router.Acquire({"b"}, bulk, 4, &ticket, nullptr, true, true, &slots);
  router.Observe("b", bulk.size(), {12000, 0, 30000, 8000, 300}, 38000, ticket);
  router.Release("b", ticket, true);
  router.Acquire({"b"}, bulk, 4, &ticket, nullptr, true, true, &slots);
  Router::RouteEstimate info;
  const auto selected = router.Acquire({"b", "a"}, turn, 4, nullptr, &info, true, true, &live);
  Expect(selected == "a" && !info.cost_ms,
         "a busy worker with only bulk data must not own the first foreground turn");
  router.Release("b", ticket, true);
  std::cout << "ok: replica-bulk-first-startup\n";
}

void ForegroundRateCannotEraseBulkDecode() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const auto turn = ScopedChat(std::string(1200, 'f'));
  const auto bulk = ScopedChat(std::string(48000, 'b'));
  Router::SlotStates live{{"a", {0, 0, 4, 4, true, 2}}};
  Router::SlotStates slots{{"a", {0, 0, 4, 2, false, 2}},
                           {"b", {0, 0, 4, 2, false, 2}}};
  std::uint64_t ticket = 0;
  router.Acquire({"b"}, bulk, 4, &ticket, nullptr, true, true, &slots);
  router.Observe("b", bulk.size(), {12000, 0, 30000, 25000, 800}, 55000, ticket);
  router.Release("b", ticket, true);
  for (int i = 0; i < 3; ++i) {
    router.Acquire({"a"}, turn, 4, &ticket, nullptr, true, true, &live);
    router.Observe("a", turn.size(), {400, 0, 200, 300, 11}, 500, ticket);
    router.Release("a", ticket, true);
  }
  Router::RouteEstimate info;
  const auto target = router.Acquire({"a", "b"}, bulk, 4, &ticket, &info, true, true, &slots);
  Expect(target == "b" && info.service_ms > 25000 && info.reserved_compute_ms > 0,
         "an unmeasured background decoder cannot win with zero decode cost");
  router.Release(target, ticket, true);
  slots.at("b").available = 0;
  Expect(router.Acquire({"a", "b"}, bulk, 4, nullptr, nullptr, true, true, &slots) == "a",
         "use the available peer even if it has no bulk samples");
  std::cout << "ok: replica-bulk-decode-prior\n";
}

void PreserveLastComputeLaneDuringBulkOverlap() {
  using Router = naim::infer::ReplicaAffinityRouter;
  const auto turn = ScopedChat(std::string(1200, 'f'));
  const auto bulk = ScopedChat(std::string(48000, 'b'));
  Router::SlotStates live{{"a", {0, 0, 4, 4, true, 2}}};
  Router::SlotStates slots{{"a", {0, 0, 4, 2, false, 2}},
                           {"b", {0, 0, 4, 2, false, 2}}};
  Router router;
  std::uint64_t ticket = 0;
  for (int i = 0; i < 3; ++i) {
    router.Acquire({"a"}, turn, 4, &ticket, nullptr, true, true, &live);
    router.Observe("a", turn.size(), {400, 0, 220, 350, 10}, 570, ticket);
    router.Release("a", ticket, true);
  }
  router.Acquire({"a"}, bulk, 4, &ticket, nullptr, true, true, &slots);
  router.Observe("a", bulk.size(), {12000, 0, 13000, 11000, 100}, 24000, ticket);
  router.Release("a", ticket, true);
  router.Acquire({"b"}, bulk, 4, &ticket, nullptr, true, true, &slots);
  router.Observe("b", bulk.size(), {12000, 0, 25500, 12000, 100}, 37500, ticket);
  router.Release("b", ticket, true);
  router.Acquire({"b"}, bulk, 4, &ticket, nullptr, true, true, &slots);
  auto &peer = slots.at("b");
  peer.busy = 1;
  peer.available = 1;
  const auto dispatch = [&] {
    std::uint64_t id = 0;
    const auto selected = router.Acquire({"a", "b"}, bulk, 4, &id, nullptr, true, true, &slots);
    router.Release(selected, id, false);
    return selected;
  };
  Expect(dispatch() == "b", "keep the last interactive lane clear during overlapping bulk");
  std::uint64_t paired = 0;
  router.Acquire({"b"}, bulk, 4, &paired, nullptr, true, true, &slots);
  live["b"] = {0, 2, 4, 2, true, 2};
  std::uint64_t foreground = 0;
  Expect(router.Acquire({"a", "b"}, turn, 4, &foreground, nullptr, true, true, &live) == "a",
         "the next foreground turn must have an idle worker");
  router.Release("a", foreground, true);
  router.Release("b", paired, true);
  peer.reserved = 3;
  Expect(dispatch() == "a", "a reserved slot cannot be used to share background work");
  peer.reserved = 2;
  peer.available = 0;
  Expect(dispatch() == "a", "never queue behind a full background pool");
  peer.available = 1;
  peer.busy = 0;
  Expect(dispatch() == "a", "wait for a matching probe before sharing a worker");
  peer.busy = 1;
  router.Release("b", ticket, false);
  Expect(dispatch() == "a", "do not pack onto unknown work");
  std::cout << "ok: replica-bulk-overlap-lane\n";
}

void BusyReplicaCannotBorrowAFullPrefixSpeedup() {
  using Router = naim::infer::ReplicaAffinityRouter;
  const auto turn = ScopedChat(std::string(560, 'f'));
  const auto bulk = ScopedChat(std::string(48000, 'b'));
  Router::SlotStates live{{"a", {1, 0, 4, 4, true, 1}},
                          {"b", {2, 1, 4, 3, true, 2}}};
  Router::SlotStates slots{{"b", {0, 0, 4, 2, false, 2}}};
  Router router;
  std::uint64_t id = 0;
  router.Acquire({"a"}, turn, 4, &id, nullptr, true, true, &live);
  router.Observe("a", turn.size(), {135, 365, 240, 360, 11}, 600, id);
  router.Release("a", id, true);
  router.Acquire({"b"}, bulk, 4, &id, nullptr, true, true, &slots);
  router.Observe("b", bulk.size(), {12000, 0, 36000, 3000, 110}, 39000, id);
  router.Release("b", id, true);
  router.Acquire({"b"}, bulk, 4, &id, nullptr, true, true, &slots);
  for (const auto& peers : {std::vector<std::string>{"a", "b"}, {"b", "a"}}) {
    std::uint64_t reply = 0;
    const auto selected = router.Acquire(peers, turn, 4, &reply, nullptr, true, true, &live);
    Expect(selected == "a", "prefer measured idle warm service to a busy borrowed prefix");
    router.Release(selected, reply, true);
  }
  live.at("a").available = 0;
  Expect(router.Acquire({"a", "b"}, turn, 4, nullptr, nullptr, true, true, &live) == "b",
         "use the busy worker when the warm worker is full");
  router.Release("b", id, true);
  std::cout << "ok: replica-busy-borrowed-prefix\n";
}

void SingleForegroundWorkerKeepsComputeDuringBurst() {
  using Router = naim::infer::ReplicaAffinityRouter;
  const auto turn = ScopedChat(std::string(1200, 'f'));
  const auto bulk = ScopedChat(std::string(48000, 'b'));
  Router::SlotStates live{{"a", {0, 0, 4, 4, true, 2}}};
  Router::SlotStates slots{{"a", {0, 0, 4, 2, false, 2}},
                           {"b", {0, 0, 4, 2, false, 2}}};
  Router router;
  std::uint64_t ticket = 0;
  for (int i = 0; i < 3; ++i) {
    router.Acquire({"a"}, turn, 4, &ticket, nullptr, true, true, &live);
    router.Observe("a", turn.size(), {400, 0, 250, 350, 11}, 0, ticket);
    router.Release("a", ticket, true);
  }
  const auto dispatch = [&](const Router::SlotStates& state) {
    auto target = router.Acquire({"a", "b"}, bulk, 4, &ticket, nullptr, true, true, &state);
    router.Release(target, ticket, false);
    return target;
  };
  Expect(dispatch(slots) == "b", "allow an idle replica to take its first bulk request");
  router.Acquire({"b"}, bulk, 4, &ticket, nullptr, true, true, &slots);
  router.Observe("b", bulk.size(), {12000, 0, 10000, 1, 1}, 0, ticket);
  router.Release("b", ticket, true);
  Expect(dispatch(slots) == "b", "a single measured interactive worker keeps its compute");
  slots.at("b").available = 0;
  Expect(dispatch(slots) == "a", "do not reserve against a full worker");
  slots.at("b").available = 2;
  slots.at("b").interactive = true;
  Expect(dispatch(slots) == "a", "disagreeing classifications cannot activate a reservation");
  std::cout << "ok: replica-single-foreground-burst\n";
}

void ComparableBulkKeepsFasterInteractiveComputeFree() {
  using Router = naim::infer::ReplicaAffinityRouter;
  const auto foreground = ScopedChat(std::string(1200, 'f'));
  const auto background = ScopedChat(std::string(48000, 'b'));
  Router::SlotStates live{{"a", {0, 0, 4, 4, true, 2}},
                          {"b", {0, 0, 4, 4, true, 2}}};
  Router::SlotStates bulk{{"a", {0, 0, 4, 2, false, 2}},
                          {"b", {0, 0, 4, 2, false, 2}}};
  const auto route = [&](double alternate_prefill_ms, bool sustained = false,
                         bool busy = false) {
    Router router;
    for (const auto* worker : {"a", "b"}) {
      const bool fast = std::string_view(worker) == "a";
      std::uint64_t ticket = 0;
      router.Acquire({worker}, foreground, 4, &ticket, nullptr, true, true, &live);
      router.Observe(worker, foreground.size(),
                     {480, 0, fast ? 250.0 : 800.0, 350, 11}, 0, ticket);
      router.Release(worker, ticket, true);
      router.Acquire({worker}, background, 4, &ticket, nullptr, true, true, &bulk);
      router.Observe(worker, background.size(),
                     {12000, 0, fast ? 12000.0 : alternate_prefill_ms, 1, 1}, 0, ticket);
      router.Release(worker, ticket, true);
    }
    if (sustained) {
      std::uint64_t ticket = 0;
      router.Acquire({"a"}, foreground, 4, &ticket, nullptr, true, true, &live);
      router.Observe("a", foreground.size(), {480, 0, 250, 350, 11}, 0, ticket);
      router.Release("a", ticket, true);
    }
    auto slots = bulk;
    if (busy) slots.at("b").busy = 1;
    Router::RouteEstimate info;
    const auto target = router.Acquire({"a", "b"}, background, 4, nullptr, &info,
                                       true, true, &slots);
    if (busy)
      Expect(info.reserved_compute_ms == 0, "do not protect compute against a busy alternate");
    else if (!sustained)
      Expect(info.reserved_compute_ms > 0 && info.reserved_compute_ms <= 600,
             "isolated turns reserve at most one foreground turn");
    return target;
  };
  Expect(route(18000, true) == "b", "protect foreground throughput across a burst");
  Expect(route(18000, true, true) == "a", "do not queue behind another busy worker");
  Expect(route(36000, true) == "a", "a burst cannot impose an unbounded bulk cost");
  Expect(route(12300) == "b", "keep the faster interactive worker free for a comparable bulk route");
  Expect(route(18000) == "a", "do not redirect bulk when the alternate is materially slower");
  std::cout << "ok: replica-reserve-interactive-compute\n";
}

void AdaptiveProbePlanningPreservesDetailedRouting() {
  using Router = naim::infer::ReplicaAffinityRouter;
  const std::vector<std::string> workers{"a", "b", "c", "d"};
  const auto warm = ScopedChat(std::string(4096, 'z'));
  Router shadow;
  const auto forecast = shadow.PlanProbes(workers, warm, 2, Router::ProbeMode::Shadow);
  Expect(forecast.workers == workers && !forecast.adaptive && forecast.shortlist.size() == 2,
         "Shadow must probe all workers and retain a two-worker forecast");
  Router::SlotStates live;
  live.shortlist = forecast.shortlist;
  const auto outside = std::find_if(workers.begin(), workers.end(), [&](const auto& worker) {
    return std::find(forecast.shortlist.begin(), forecast.shortlist.end(), worker) == forecast.shortlist.end();
  });
  for (const auto& worker : workers)
    live[worker] = {worker == *outside ? 2u : 0u, 0, 2, 1, true, 1};
  Router::RouteEstimate estimate;
  const auto selected = shadow.Acquire(workers, warm, 2, nullptr, &estimate, true, true, &live);
  Expect(selected == *outside && estimate.shadow_contains_chosen == false &&
             shadow.ProbeStatistics().shadow_missed == 1,
         "Shadow must record an excluded winner without changing its route");
  shadow.Release(selected);

  Router router;
  Router::SlotStates warm_live{{"c", {0, 0, 2, 1, true, 1}}};
  router.Release(router.Acquire({"c"}, warm, 2, nullptr, nullptr, true, true, &warm_live));
  const auto warm_plan = router.PlanProbes(workers, warm, 2, Router::ProbeMode::Adaptive);
  Expect(warm_plan.adaptive && warm_plan.workers == warm_plan.shortlist &&
             warm_plan.workers.size() == 2 && warm_plan.workers.front() == "c",
         "A warm continuation should probe its historically warm worker first");
  Router::SlotStates incomplete{{warm_plan.workers.back(), {0, 0, 2, 1, false, 1}}};
  incomplete.shortlist = warm_plan.shortlist;
  incomplete.adaptive = true;
  const auto fallback = router.Acquire(workers, warm, 2, nullptr, &estimate, true, true, &incomplete);
  Expect(fallback == warm_plan.workers.back() && estimate.shortlist_fallback &&
             estimate.prefix_bytes == 0 && router.ProbeStatistics().fallback == 1,
         "A failed probe must not turn historical affinity into a cache match");
  router.Release(fallback, 0, false);
  incomplete.timed_out_workers = {warm_plan.workers.front()};
  auto timed_out = router.Acquire(workers, warm, 2, nullptr, nullptr, true, true, &incomplete);
  router.Release(timed_out, 0, false);
  const auto backed_off = router.PlanProbes(workers, warm, 2, Router::ProbeMode::Adaptive, true);
  Expect(std::find(backed_off.workers.begin(), backed_off.workers.end(), incomplete.timed_out_workers.front()) ==
             backed_off.workers.end() && !backed_off.fallback_worker.empty(),
         "a slow KV probe must leave space for a bounded alternate");
  const auto slow = incomplete.timed_out_workers.front();
  const auto responsive = router.Acquire(workers, warm, 2, nullptr, &estimate,
                                         true, true, nullptr, true, nullptr, true, slow);
  Expect(responsive != slow && estimate.timed_out_workers_skipped == 1,
         "a known KV timeout should also protect an ordinary model route");
  Expect(router.Acquire({slow}, warm, 2, nullptr, &estimate,
                        true, true, nullptr, true, nullptr, true) == slow,
         "KV timeout must not block the last ready model endpoint");
  const auto after_failure = router.PlanProbes(workers, warm, 2, Router::ProbeMode::Adaptive);
  Expect(after_failure.workers.front() == "c", "A probe failure must not erase a successful history");
  Router::SlotStates full{{after_failure.workers.front(), {2, 2, 2, 0, false, 1}},
                          {after_failure.workers.back(), {0, 2, 2, 0, false, 1}}};
  full.shortlist = after_failure.shortlist;
  full.adaptive = true;
  const auto other = router.Acquire(workers, warm, 2, nullptr, &estimate, true, true, &full);
  Expect(!other.empty() && std::find(full.shortlist.begin(), full.shortlist.end(), other) == full.shortlist.end() &&
             estimate.shortlist_fallback && estimate.prefix_bytes == 0,
         "A saturated shortlist must allow a cold fallback outside the pair");
  router.Release(other, 0, false);
  std::cout << "ok: adaptive-kv-probes-safe-fallback\n";
}

void AdaptiveProbePlanningUsesSpeedAndSpreadsColdTraffic() {
  using Router = naim::infer::ReplicaAffinityRouter;
  Router router;
  const std::vector<std::string> workers{"a", "b", "c", "d"};
  const auto request = ScopedChat(std::string(16000, 'v'));
  std::set<std::string> first_workers;
  for (int i = 0; i < 12; ++i) {
    const auto plan = router.PlanProbes(workers, request, 1, Router::ProbeMode::Adaptive);
    Expect(plan.workers.size() == 2 && plan.workers.front() != plan.workers.back(),
           "Adaptive mode must not exceed two distinct probes");
    first_workers.insert(plan.workers.front());
  }
  Expect(first_workers.size() == workers.size(), "Cold unmeasured workers must share probe opportunities");
  for (std::size_t i = 0; i < workers.size(); ++i)
    router.Observe(workers[i], request.size(), {4000, 0, i == 2 ? 200.0 : 1600.0, 400, 50});
  const auto calibrated = router.PlanProbes(workers, request, 1, Router::ProbeMode::Adaptive);
  Expect(calibrated.workers.front() == "c", "A large cold prefill should probe the measured faster worker");
  Router::SlotStates solo{{"c", {0, 0, 1, 1, false, 0}}};
  const auto busy = router.Acquire({"c"}, request, 1, nullptr, nullptr, true, true, &solo);
  const auto contention = router.PlanProbes(workers, request, 1, Router::ProbeMode::Adaptive);
  Expect(std::find(contention.workers.begin(), contention.workers.end(), busy) == contention.workers.end(),
         "A fully occupied faster worker should give way to free compute");
  router.Release(busy, 0, false);
  std::cout << "ok: adaptive-kv-probes-measured-cold-fairness\n";
}

void LongBackgroundRequestsQueueWithoutUsingInteractiveSlots() {
  using namespace std::chrono_literals;
  using naim::infer::UserKvSlots;
  using Json = nlohmann::ordered_json;
  const std::string key(64, 'a');
  const std::string scope(64, 'b');
  const auto ordinary = [&] {
    return Json{{"__naim_kv_scope", scope},
                {"__naim_kv_proof", naim::ComputeHmacSha256Hex(key, scope)}};
  };
  auto interactive = ordinary();
  interactive["__naim_kv_proof"] = naim::ComputeHmacSha256Hex(key, "interactive:" + scope);
  auto probe = interactive;
  probe["hashes"] = Json::array();
  UserKvSlots slots(4, key);
  auto first = ordinary();
  auto active = slots.Acquire(first, {}, 128, UserKvSlots::kHeavyBackgroundPromptTokens);
  const bool visible_before_prefill = slots.Match(probe).at("heavy_background") == true;
  auto turn = slots.Acquire(interactive, {}, UserKvSlots::kHeavyBackgroundPromptBytes);
  const bool interactive_granted = turn != nullptr && interactive.at("__naim_interactive") == true;
  turn.reset();

  std::atomic<bool> cancel_first{false};
  std::promise<void> first_entered;
  auto canceled = std::async(std::launch::async, [&] {
    auto request = ordinary();
    bool entered = false;
    return slots.Acquire(request, [&] {
      if (!std::exchange(entered, true)) first_entered.set_value();
      return cancel_first.load();
    }, UserKvSlots::kHeavyBackgroundPromptBytes);
  });
  first_entered.get_future().wait();
  std::promise<void> second_entered;
  auto second = std::async(std::launch::async, [&] {
    auto request = ordinary();
    bool entered = false;
    return slots.Acquire(request, [&] {
      if (!std::exchange(entered, true)) second_entered.set_value();
      return false;
    }, UserKvSlots::kHeavyBackgroundPromptBytes);
  });
  second_entered.get_future().wait();
  auto third = std::async(std::launch::async, [&] {
    auto request = ordinary();
    return slots.Acquire(request, {}, UserKvSlots::kHeavyBackgroundPromptBytes);
  });

  // Finish all waits before assertions. The later waiter deliberately has
  // no cancellation poll and must be woken when the heavy lease releases.
  const bool second_waited = second.wait_for(25ms) == std::future_status::timeout;
  const bool third_waited = third.wait_for(0ms) == std::future_status::timeout;
  auto small = ordinary();
  auto small_lease = slots.Acquire(small, {}, UserKvSlots::kHeavyBackgroundPromptBytes, 12);
  const bool known_small_granted = small_lease != nullptr;
  small_lease.reset();
  cancel_first = true;
  const bool canceled_without_lease = canceled.get() == nullptr;
  active.reset();
  auto second_lease = second.get();
  const bool third_still_waited = third.wait_for(25ms) == std::future_status::timeout;
  second_lease.reset();
  const bool third_woke = third.get() != nullptr;
  const bool cleared = slots.Match(probe).at("heavy_background") == false;
  Expect(visible_before_prefill && interactive_granted && known_small_granted && second_waited &&
             third_waited && canceled_without_lease && third_still_waited && third_woke && cleared,
         "heavy work must wait and wake in order while signed interactive and known small work proceed");
  std::cout << "ok: worker-heavy-background-queue\n";
}

void ColdInteractivePrefersAnUncontestedWorker() {
  using Router = naim::infer::ReplicaAffinityRouter;
  const auto body = ScopedChat(std::string(4096, 'z'));
  Router router;
  Router::SlotStates live{{"a", {0, 0, 4, 4, true, 2, true}},
                          {"b", {0, 0, 4, 4, true, 2, false}}};
  Expect(router.Acquire({"a", "b"}, body, 4, nullptr, nullptr,
                        true, true, &live, true) == "b",
         "verified cold traffic must see the heavy reservation before the first KV batch");
  live["a"].matched = router.PrefixHashes(body).size();
  Expect(router.Acquire({"a", "b"}, body, 4, nullptr, nullptr,
                        true, true, &live, true) == "a",
         "an uncontested peer must not evict a useful warm prefix by default");
  Expect(router.Acquire({"a"}, body, 4, nullptr, nullptr,
                        true, true, &live, true) == "a",
         "a heavy lease must not reject the last ready eligible worker");
  live["a"].matched = 0;
  live["a"].busy = 1;
  live["a"].available = 3;
  router.Observe("a", body.size(), {4096, 0, 100, 50, 20});
  router.Observe("b", body.size(), {4096, 0, 900, 50, 20});
  Expect(router.Acquire({"a", "b"}, body, 4, nullptr, nullptr,
                        true, true, &live, true) == "a",
         "a known faster cold route must not be discarded solely for a heavy lease");
  std::cout << "ok: replica-heavy-background-cold-preference\n";
}

void IdleContinuationKeepsItsLivePrefixAfterBusySamples() {
  using Router = naim::infer::ReplicaAffinityRouter;
  const std::vector<std::string> workers{"a", "b"};
  const auto seed = ScopedChat(std::string(5020, 'z'));
  auto continuation = nlohmann::json::parse(seed);
  continuation["messages"].push_back({{"role", "user"}, {"content", std::string(1300, 'n')}});
  continuation["stream"] = true;
  const auto body = continuation.dump();
  Router router;
  const auto matched = router.PrefixHashes(seed).size();
  const Router::SlotState cold{0, 0, 2, 2, true, 1};
  const Router::SlotState warm{matched, 0, 2, 2, true, 1};
  Router::SlotStates live{{"a", cold}, {"b", cold}};
  Router::RouteEstimate estimate;
  const auto work = *naim::infer::DescribeModelWork("/v1/chat/completions", body);
  const auto route = [&] {
    return router.Acquire(workers, body, 2, nullptr, &estimate,
                          true, true, &live, true, &work, false);
  };
  for (const auto& worker : workers) {
    std::uint64_t ticket = 0;
    router.Acquire({worker}, seed, 2, &ticket, nullptr, true, true, &live);
    router.Observe(worker, seed.size(), {.prompt_tokens = 1800,
        .prompt_ms = worker == "a" ? 400.0 : 5100.0,
        .predicted_ms = worker == "a" ? 700.0 : 2300.0, .predicted_tokens = 30},
        0, ticket);
    router.Release(worker, ticket);
  }
  const auto sample_count = naim::infer::ReplicaCostProfile::kRankingSamples;
  const auto observe_first = [&](const std::string& worker, double first, double finish,
                                 std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
      std::uint64_t ticket = 0;
      router.Acquire({worker}, body, 2, &ticket, &estimate, true, true, &live, false, &work);
      router.ObserveExecution(worker, work, estimate, {finish, first});
      router.Release(worker, ticket);
    }
  };
  observe_first("a", 400, 1100, sample_count);
  live["b"] = {matched, 1, 2, 1, true, 1};
  observe_first("b", 1000, 2100, sample_count);
  for (int i = 0; i < 2; ++i) {
    std::uint64_t ticket = 0;
    router.Acquire({"b"}, body, 2, &ticket, nullptr, true, true, &live);
    router.Observe("b", body.size(), {.prompt_tokens = 40, .cached_tokens = 1800,
        .prompt_ms = 1000, .predicted_ms = 900, .predicted_tokens = 30}, 2100, ticket);
    router.Release("b", ticket);
  }
  Expect(route() == "a", "a busy warm replica must use normal contention ranking");
  live["b"] = warm;
  Expect(route() == "b" && estimate.prefix_bytes >= 5084 && estimate.warm &&
             estimate.wait_ms == 0 && estimate.forecast,
         "an idle continuation must retain its live prefix after slow busy samples");
  Expect(router.Acquire(workers, body, 2, nullptr, &estimate, true, true,
                        &live, true, &work, false, "a") == "a",
         "live-prefix preference must respect the explicit baseline");
  live["b"].heavy_background = true;
  Expect(route() == "a", "a heavy background reservation must disable the idle preference");
  live["b"] = warm;
  live["b"].matched = 1;
  Expect(route() == "a", "a shared system header must use normal cost ranking");
  live["b"] = warm;
  live["a"].matched = matched;
  Expect(route() == "a", "two substantial idle prefixes must use normal cost ranking");
  live["a"] = cold;
  std::uint64_t pending = 0;
  router.Acquire({"b"}, seed, 2, &pending, nullptr, true, true, &live);
  Expect(route() == "a", "a newer lease must disable the idle preference");
  router.Release("b", pending);
  live["b"].interactive = false;
  Expect(route() == "a", "a disagreeing live probe must disable the idle preference");
  live["b"] = warm;
  Expect(router.Acquire({"a"}, body, 2, nullptr, &estimate, true, true, &live, true) == "a" &&
             !estimate.warm,
         "a live prefix on an ineligible worker must be skipped");
  observe_first("b", 1000, 2100, sample_count - 1);
  Expect(route() == "b", "too few idle first-text samples must keep the live prefix");
  observe_first("b", 1000, 2100, 1);
  Expect(route() == "a", "a measured idle first-text gain can justify cold prefill");
  std::cout << "ok: replica-idle-continuation-live-prefix\n";
}

void ProfileRoutesMeasuredColdAndWarmWorkers() {
  using Router = naim::infer::ReplicaAffinityRouter;
  const std::vector<std::string> workers{"a", "b", "c"};
  const auto request = ScopedChat(std::string(4096, 'z'));
  auto work = *naim::infer::DescribeModelWork("/v1/chat/completions", request);
  work.streaming = true;
  Router router;
  const auto train = [&](const std::string& worker, Router::SlotState state,
                         double first, double finish) {
    Router::SlotStates live{{worker, state}};
    Router::RouteEstimate estimate;
    for (std::size_t i = 0; i < naim::infer::ReplicaCostProfile::kRankingSamples; ++i) {
      auto chosen = router.Acquire({worker}, request, 1, nullptr, &estimate,
                                   true, true, &live, false, &work, true);
      Expect(chosen == worker, "training worker must be eligible");
      router.ObserveExecution(chosen, work, estimate, {finish, first});
      router.Release(chosen);
    }
  };
  const Router::SlotState cold{0, 0, 1, 1, true, 0};
  const Router::SlotState warm{2, 0, 1, 1, true, 0};
  train("a", cold, 100, 450);
  train("b", cold, 250, 400);
  train("c", cold, 350, 600);
  train("b", warm, 25, 100);

  Router::SlotStates live{{"a", cold}, {"b", cold}, {"c", cold}};
  Router::RouteEstimate estimate;
  const auto route = [&] {
    return router.Acquire(workers, request, 1, nullptr, &estimate,
                          true, true, &live, true, &work, true, "c");
  };
  Expect(route() == "a" && estimate.profile_selected && estimate.forecast &&
             estimate.forecast->first_ms == 100 &&
             estimate.forecast->finish_ms == 450,
         "interactive streams must choose the calibrated first-text cost");
  Expect(router.Acquire(workers, request, 1, nullptr, &estimate, true, true,
                        &live, true, &work, true, "b") == "b" && !estimate.profile_selected,
         "first-text gains must preserve the baseline completion tail");
  live["b"] = warm;
  Expect(route() == "b" && estimate.warm && estimate.forecast->first_ms == 25,
         "a verified warm cost should change the preferred worker");
  live["b"] = {2, 1, 1, 0, true, 0};
  Expect(route() == "a" && !estimate.warm, "a full warm worker must be excluded");
  live["a"] = {0, 1, 1, 0, true, 0};
  live.erase("c");
  Expect(route() == "c" && !estimate.warm,
         "a missing probe can fall back to a ready cold peer without cache credit");
  live["c"] = {0, 1, 1, 0, true, 0};
  Expect(route() == "c" && !estimate.profile_selected,
         "a transient full-slot snapshot must preserve the eligible queue route");
  Expect(router.Acquire({}, request, 1, nullptr, &estimate, true, true,
                        &live, true, &work, true).empty(),
         "no ready replicas must fail without a route");
  std::cout << "ok: model-profiles-measured-routes-and-availability\n";
}

void ModelProfileKindsAndBounds() {
  using namespace naim::infer;
  using Router = ReplicaAffinityRouter;
  const auto image = DescribeModelWork("/v1/images/generations",
      R"({"width":1024,"height":1024,"steps":40,"n":2})");
  const auto audio = DescribeModelWork("/v1/audio/transcriptions", "multipart");
  const auto embedding = DescribeModelWork("/v1/embeddings", R"({"input":"hello"})");
  const auto rerank = DescribeModelWork("/v1/rerank", "{}");
  Expect(image && image->workload == ModelWorkload::Image && image->size_class == 2 &&
             audio && audio->workload == ModelWorkload::Audio &&
             embedding && embedding->workload == ModelWorkload::Embedding &&
             rerank && rerank->workload == ModelWorkload::Rerank &&
             !DescribeModelWork("/health", ""),
         "workload profiles must match only supported inference routes");
  ReplicaCostProfile profile;
  for (int i = 0; i < 36; ++i) {
    const auto forecast = profile.Predict("a", *image, false, false, 40, 0, 0);
    profile.Observe("a", *image, false, false, 40, forecast, {i == 35 ? 200.0 : 140.0, {}});
  }
  const auto forecast = profile.Predict("a", *image, false, false, 40, 0, 0);
  Expect(forecast.samples == 32 && forecast.finish_ms == 158 &&
             forecast.finish_tail_ms >= forecast.finish_ms && !forecast.first_ms,
         "image calibration must bound history and measure completion only");
  Expect(profile.Predict("a", *audio, false, false, 0, 0, 0).samples == 0,
         "measurements must not transfer between workload types");
  std::vector<std::string> workers;
  for (int i = 0; i < 30; ++i) workers.push_back(std::to_string(i));
  Router router;
  const auto body = ScopedChat("stable prefix");
  Expect(router.PlanProbes(workers, body, 1, Router::ProbeMode::Shadow).workers.size() ==
             Router::kMaxShadowProbes &&
             router.PlanProbes(workers, body, 1, Router::ProbeMode::Adaptive).workers.size() == 2,
         "probe fan-out must remain bounded as the group grows");
  std::cout << "ok: model-profiles-workloads-and-probe-bounds\n";
}

void StreamForecastMeasuresOnlyFirstText() {
  using naim::infer::ModelResponseObservation;
  ModelResponseObservation response;
  response.Read("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n", 1);
  response.Read("Transfer-Encoding: chunked\r\n\r\n", 2);
  const auto chunk = [&response](std::string_view text, double elapsed) {
    std::ostringstream size;
    size << std::hex << text.size();
    response.Read(size.str() + "\r\n" + std::string(text) + "\r\n", elapsed);
  };
  chunk("data: {\"choices\":[{\"delta\":{\"role\":\"assistant\"}}]}\n\n", 3);
  chunk("data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"private\"}}]}\n\n", 4);
  Expect(!response.FirstTextMs(), "role and reasoning must not count as text");
  chunk("data: {\"choices\":[{\"delta\":", 5);
  chunk("{\"content\":\"ok\"}}]}\n\n", 6);
  Expect(response.FirstTextMs() == 6 && !response.Succeeded(),
         "the first complete text delta must be measured across chunk boundaries");
  chunk("data: [DONE]\n\n", 7);
  Expect(response.HoldBoundary() && !response.Completed(),
         "hold the terminal data line until the HTTP response is complete");
  response.Read("0\r\n", 8);
  Expect(!response.Completed(), "a partial final chunk must not confirm transport completion");
  response.Read("\r\n", 9);
  Expect(response.Status() == 200 && response.Succeeded(), "the final chunk closes the sample");

  const std::string header = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n";
  const std::string reply = "data: [DONE]\r\ndata: other\r\n\r\n: comment\r\n"
      "data:[DONE]\r\n\r\n";
  ModelResponseObservation split;
  for (const char byte : header + reply) split.Read(std::string_view(&byte, 1), 0);
  Expect(split.HoldBoundary() == header.size() + reply.rfind("\r\n\r\n") &&
             !split.Completed(),
         "a multiline event is not terminal; split CRLF preserves the terminal wire boundary");
  split.EndOfInput();
  Expect(split.Succeeded(), "EOF completes a close-delimited stream with a terminal event");

  ModelResponseObservation malformed;
  malformed.Read(header + "data: [DONE]\n", 0);
  malformed.EndOfInput();
  Expect(!malformed.Completed(), "an unterminated SSE event is not a successful response");
  ModelResponseObservation rejected;
  rejected.Read("HTTP/1.1 503 Service Unavailable\r\n\r\n", 1);
  Expect(!rejected.Succeeded() && rejected.Status() == 503, "failed replies must not train profiles");
  std::cout << "ok: model-forecast-stream-first-text\n";
}

void TimingsAreRead() {
  const auto timing = naim::infer::ReplicaAffinityRouter::ParseTimings(
      R"({"cache_n":21,"prompt_n":4,"prompt_ms":60.9,"predicted_ms":31.9,"predicted_n":2})");
  Expect(timing && timing->prompt_tokens == 4 && timing->cached_tokens == 21 &&
             timing->prompt_ms > 60 && timing->predicted_ms > 31 &&
             timing->predicted_tokens == 2,
         "llama-server timings must be read");
  Expect(!naim::infer::ReplicaAffinityRouter::ParseTimings(R"({"prompt_n":4})"),
         "timings without prompt_ms must be refused");
  std::cout << "ok: replica-cost-timings\n";
}

}  // namespace

int replica_affinity_router_tests() {
  ConversationStaysOnItsReplica();
  SharedSystemPrefixSurvivesSuffixChanges();
  NewRequestsGoToTheFreeReplica();
  ShadowPreviewPreservesColdRotation();
  BusyReplicaGivesWayAndGoneReplicaIsSkipped();
  RecordStaysBounded();
  ColdConversationGoesToTheFastFreeReplica();
  WarmPrefixStaysOnTheSlowReplica();
  FastReplicaCanWinWithWorkInFlight();
  WarmContinuationUsesSpareSlotWhenAllReplicasAreBusy();
  BusyFastReplicaGivesWay();
  DecodeBreaksWarmReplicaTie();
  FailedLeaseDoesNotCreateAffinity();
  AffinityUsesTheUserScope();
  MeasuredLongRequestsSplitAndPreserveShortWarmTurn();
  OnlyMatchingCacheRequestsUseSignedHints();
  OutputHistorySeparatesRequestLimits();
  WarmSlotSurvivesWeakPrefixAndUnmeasuredPeer();
  LiveWorkerStateOverridesHistory();
  InteractiveColdTiesRequireAgreementAndSuccess();
  LongBackgroundPrefillChangesInteractiveCost();
  LongBackgroundPrefillsPreferAvailableCompute();
  StaleProbeCannotOverfillReplica();
  ColdPrefillsAccountForSharedCompute();
  WarmInteractiveTrafficBootstrapsWithoutBackgroundDecode();
  ColdInteractiveAvoidsAnOutstandingLongPrefill();
  InteractiveDecodeUsesLocalElapsedTime();
  ResponsivePrefillLearnsFromVerifiedOverlap();
  BulkSampleDuringStartupDoesNotCalibrateForeground();
  ForegroundRateCannotEraseBulkDecode();
  PreserveLastComputeLaneDuringBulkOverlap();
  BusyReplicaCannotBorrowAFullPrefixSpeedup();
  SingleForegroundWorkerKeepsComputeDuringBurst();
  ComparableBulkKeepsFasterInteractiveComputeFree();
  AdaptiveProbePlanningPreservesDetailedRouting();
  AdaptiveProbePlanningUsesSpeedAndSpreadsColdTraffic();
  LongBackgroundRequestsQueueWithoutUsingInteractiveSlots();
  ColdInteractivePrefersAnUncontestedWorker();
  IdleContinuationKeepsItsLivePrefixAfterBusySamples();
  ProfileRoutesMeasuredColdAndWarmWorkers();
  ModelProfileKindsAndBounds();
  StreamForecastMeasuresOnlyFirstText();
  TimingsAreRead();
  return 0;
}
