#include "naim/runtime/infer/runtime/llama_prompt_cache_policy.h"

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include "naim/runtime/infer/runtime/replica_affinity_router.h"
#include "naim/security/crypto_utils.h"

namespace naim::infer {

struct UserKvSlotsTestAccess {
  static auto WithGrace(int count, std::string key, std::chrono::milliseconds grace) {
    return UserKvSlots(count, std::move(key), grace);
  }

  static auto ObserveAfterBurst(UserKvSlots& pool, std::chrono::milliseconds elapsed) {
    const std::lock_guard lock(pool.mutex_);
    pool.burst_ended_at_ = UserKvSlots::Clock::now();
    pool.ObserveInteractiveArrival(pool.burst_ended_at_ + elapsed);
    return pool.next_burst_grace_;
  }

  static void AgeBurst(UserKvSlots& pool, std::chrono::milliseconds elapsed) {
    const std::lock_guard lock(pool.mutex_);
    if (pool.burst_ended_at_ == UserKvSlots::Clock::time_point::min()) {
      throw std::logic_error("expected a completed interactive burst");
    }
    pool.burst_ended_at_ -= elapsed;
  }
};

}  // namespace naim::infer

namespace {

using Json = nlohmann::ordered_json;
using Pool = naim::infer::UserKvSlots;
using Timing = naim::infer::UserKvSlotsTestAccess;
using namespace std::chrono_literals;
const std::string kTestKey(64, '1');

void Expect(bool condition, std::string_view message) {
  if (!condition) throw std::runtime_error(std::string(message));
}

Json Chat(char owner, bool interactive) {
  const std::string scope(64, owner);
  return {{"__naim_kv_scope", scope},
          {"__naim_kv_proof", naim::ComputeHmacSha256Hex(
                                  kTestKey, interactive ? "interactive:" + scope : scope)},
          {"messages", Json::array({{{"role", "user"}, {"content", "fixture"}}})}};
}

Json Probe(const Json& chat, const char* hash_field) {
  return {{"__naim_kv_scope", chat.at("__naim_kv_scope")},
          {"__naim_kv_proof", chat.at("__naim_kv_proof")},
          {hash_field, naim::infer::ReplicaAffinityRouter{}.PrefixHashes(chat.dump())}};
}

class QueuedRequest {
 public:
  QueuedRequest(Pool& pool, Json payload)
      : payload(std::move(payload)), queued_(entered_.get_future()),
        work_(std::async(std::launch::async, [&pool, this] {
          bool entered = false;
          return pool.Acquire(this->payload, [&] {
            if (!entered) {
              entered = true;
              entered_.set_value();
            }
            return canceled_.load();
          }, &queue_ms_, &preference_distance_, &burst_extension_);
        })) {}

  ~QueuedRequest() {
    Cancel();
    if (work_.valid()) work_.wait();
  }

  void WaitUntilQueued() {
    Expect(queued_.wait_for(2s) == std::future_status::ready, "request reached the slot queue");
  }

  void Cancel() { canceled_.store(true); }

  bool Ready() const { return work_.wait_for(0ms) == std::future_status::ready; }

  std::unique_ptr<Pool::Lease> Take() {
    Expect(work_.wait_for(2s) == std::future_status::ready, "slot waiter completed");
    return work_.get();
  }

  double QueueMs() const { return queue_ms_; }
  std::size_t PreferenceDistance() const { return preference_distance_; }
  bool BurstExtension() const { return burst_extension_; }

  Json payload;

 private:
  std::atomic<bool> canceled_{false};
  std::promise<void> entered_;
  std::future<void> queued_;
  double queue_ms_ = -1;
  std::size_t preference_distance_ = 0;
  bool burst_extension_ = false;
  std::future<std::unique_ptr<Pool::Lease>> work_;
};

void MeasuresOnlySlotWait() {
  Pool pool(1, kTestKey);
  auto first = Chat('a', true);
  double immediate_ms = -1;
  auto held = pool.Acquire(first, {}, &immediate_ms);
  Expect(held && immediate_ms == 0, "an immediate slot grant has zero queue wait");

  QueuedRequest next(pool, Chat('b', true));
  next.WaitUntilQueued();
  held.reset();
  auto admitted = next.Take();
  Expect(admitted && next.QueueMs() > 0, "a blocked slot grant records the queue wait");
}

Json LongInteractive(char owner) {
  auto request = Chat(owner, true);
  request["messages"][0]["content"] = std::string(4096, 'x');
  return request;
}

void ShortInteractiveCanPassHeadOnlyOnce() {
  Pool pool(1, kTestKey);
  auto existing = Chat('a', false);
  auto held = pool.Acquire(existing);
  QueuedRequest long_request(pool, LongInteractive('b'));
  long_request.WaitUntilQueued();
  QueuedRequest first_short(pool, Chat('c', true));
  first_short.WaitUntilQueued();
  QueuedRequest second_short(pool, Chat('d', true));
  second_short.WaitUntilQueued();

  held.reset();
  auto shortest = first_short.Take();
  Expect(shortest && first_short.PreferenceDistance() == 1, "the next much shorter prompt can pass the oldest");
  shortest.reset();
  auto oldest = long_request.Take();
  Expect(oldest && long_request.PreferenceDistance() == 0, "one bypass is the maximum for an older prompt");
  oldest.reset();
  Expect(second_short.Take() != nullptr, "the next short request still receives a slot");
}

void ShortPreferenceCanPassThreeLongWaiters() {
  Pool pool(1, kTestKey);
  auto existing = Chat('a', false);
  auto held = pool.Acquire(existing);
  QueuedRequest first(pool, LongInteractive('b'));
  first.WaitUntilQueued();
  QueuedRequest second(pool, LongInteractive('c'));
  second.WaitUntilQueued();
  QueuedRequest third(pool, LongInteractive('d'));
  third.WaitUntilQueued();
  QueuedRequest short_request(pool, Chat('e', true));
  short_request.WaitUntilQueued();
  QueuedRequest next_short(pool, Chat('f', true));
  next_short.WaitUntilQueued();

  held.reset();
  auto lease = short_request.Take();
  Expect(lease && short_request.PreferenceDistance() == 3,
         "the first short request can pass three consecutive long waiters");
  for (auto* older : {&first, &second, &third}) {
    lease.reset();
    lease = older->Take();
    Expect(lease && older->PreferenceDistance() == 0,
           "each crossed waiter keeps the next slot before another preference");
  }
  lease.reset();
  Expect(next_short.Take() != nullptr && next_short.PreferenceDistance() == 0,
         "the later short request acquires after the protected waiters");
}

void CancelingProtectedHeadPreservesOtherTurns() {
  Pool pool(1, kTestKey);
  auto existing = Chat('a', false);
  auto held = pool.Acquire(existing);
  QueuedRequest first(pool, LongInteractive('b'));
  first.WaitUntilQueued();
  QueuedRequest second(pool, LongInteractive('c'));
  second.WaitUntilQueued();
  QueuedRequest short_request(pool, Chat('d', true));
  short_request.WaitUntilQueued();
  QueuedRequest next_short(pool, Chat('e', true));
  next_short.WaitUntilQueued();

  held.reset();
  auto lease = short_request.Take();
  Expect(lease && short_request.PreferenceDistance() == 2, "both older requests were passed");
  first.Cancel();
  Expect(!first.Take(), "the protected head can cancel while another lease is active");
  lease.reset();
  lease = second.Take();
  Expect(lease && second.PreferenceDistance() == 0,
         "canceling the oldest does not discard the next crossed waiter's turn");
  lease.reset();
  Expect(next_short.Take() != nullptr && next_short.PreferenceDistance() == 0,
         "the next short request can proceed after the protected waiter");
}

void PreferenceCannotPassAnOlderPromptWithoutEnoughSavings() {
  Pool pool(1, kTestKey);
  auto existing = Chat('a', false);
  auto held = pool.Acquire(existing);
  QueuedRequest first(pool, LongInteractive('b'));
  first.WaitUntilQueued();
  auto medium = Chat('c', true);
  medium["messages"][0]["content"] = std::string(2500, 'x');
  QueuedRequest second(pool, std::move(medium));
  second.WaitUntilQueued();
  auto smaller = Chat('d', true);
  smaller["messages"][0]["content"] = std::string(1800, 'x');
  QueuedRequest third(pool, std::move(smaller));
  third.WaitUntilQueued();

  held.reset();
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (!first.Ready() && !second.Ready() && !third.Ready() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  Expect(first.Ready() || second.Ready() || third.Ready(), "normal admission grants the slot");
  auto* admitted = first.Ready() ? &first : (second.Ready() ? &second : &third);
  auto lease = admitted->Take();
  Expect(lease && admitted->PreferenceDistance() == 0,
         "savings against the oldest alone do not justify a preference");
}

enum class ShortBurstCase { normal, aged, canceled_successor };

void AdjacentShortPromptsCanShareOneBoundedExtension(ShortBurstCase scenario) {
  Pool pool(1, kTestKey);
  auto existing = Chat('a', false);
  auto held = pool.Acquire(existing);
  QueuedRequest head(pool, LongInteractive('b'));
  head.WaitUntilQueued();
  QueuedRequest first(pool, Chat('c', true));
  first.WaitUntilQueued();
  QueuedRequest second(pool, Chat('d', true));
  second.WaitUntilQueued();
  QueuedRequest third(pool, Chat('e', true));
  third.WaitUntilQueued();

  held.reset();
  auto lease = first.Take();
  Expect(lease && first.PreferenceDistance() == 1 && !first.BurstExtension(),
         "only the first short grant can establish a burst extension");
  if (scenario == ShortBurstCase::aged) std::this_thread::sleep_for(1050ms);
  if (scenario == ShortBurstCase::canceled_successor) {
    second.Cancel();
    Expect(!second.Take(), "canceling the adjacent waiter does not consume the extension");
  }
  lease.reset();
  if (scenario != ShortBurstCase::aged) {
    auto& successor = scenario == ShortBurstCase::normal ? second : third;
    lease = successor.Take();
    Expect(lease && successor.PreferenceDistance() == 1 && successor.BurstExtension(),
           "the adjacent short request uses the one available extension");
    lease.reset();
  }
  lease = head.Take();
  Expect(lease && head.PreferenceDistance() == 0 && !head.BurstExtension(),
         "the head receives the next slot after the extension is used or expires");
  lease.reset();
  if (scenario == ShortBurstCase::normal) {
    Expect(third.Take() != nullptr && !third.BurstExtension(),
           "a third short request cannot extend the burst again");
  }
}

void InterveningLongPromptPreventsShortBurstExtension() {
  Pool pool(1, kTestKey);
  auto existing = Chat('a', false);
  auto held = pool.Acquire(existing);
  QueuedRequest head(pool, LongInteractive('b'));
  head.WaitUntilQueued();
  QueuedRequest first(pool, Chat('c', true));
  first.WaitUntilQueued();
  QueuedRequest block(pool, LongInteractive('d'));
  block.WaitUntilQueued();
  QueuedRequest last(pool, Chat('e', true));
  last.WaitUntilQueued();

  held.reset();
  auto lease = first.Take();
  Expect(lease && first.PreferenceDistance() == 1, "the first short request can take its turn");
  lease.reset();
  lease = head.Take();
  Expect(lease && head.PreferenceDistance() == 0,
         "an intervening long request prevents a second short turn");
}

void SimilarInteractivePromptsUseNormalAdmission() {
  Pool pool(1, kTestKey);
  auto existing = Chat('a', false);
  auto held = pool.Acquire(existing);
  QueuedRequest first(pool, Chat('b', true));
  first.WaitUntilQueued();
  QueuedRequest second(pool, Chat('c', true));
  second.WaitUntilQueued();

  held.reset();
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (!first.Ready() && !second.Ready() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  Expect(first.Ready() || second.Ready(), "a comparable prompt can acquire the free slot");
  auto* admitted = first.Ready() ? &first : &second;
  auto* waiting = admitted == &first ? &second : &first;
  auto lease = admitted->Take();
  Expect(lease && admitted->PreferenceDistance() == 0, "similar prompts do not use the preference");
  lease.reset();
  Expect(waiting->Take() != nullptr && waiting->PreferenceDistance() == 0, "both requests receive a slot");
}

void SameOwnerPrefixMakesAnInteractivePromptShorter() {
  Pool pool(1, kTestKey);
  auto warm_input = LongInteractive('a');
  auto held = pool.Acquire(warm_input);
  held->Commit(900);
  QueuedRequest cold(pool, LongInteractive('b'));
  cold.WaitUntilQueued();
  QueuedRequest warm(pool, LongInteractive('a'));
  warm.WaitUntilQueued();

  held.reset();
  auto warm_lease = warm.Take();
  Expect(warm_lease && warm.PreferenceDistance() == 1 && warm.payload.at("cache_prompt") == true,
         "the verified owner's reusable prefix can justify the one preference");
  warm_lease.reset();
  const auto cold_lease = cold.Take();
  Expect(cold_lease && cold.payload.at("cache_prompt") == false,
         "a different owner cannot receive the prefix");
}

void AgedInteractiveCannotBePassed() {
  Pool pool(1, kTestKey);
  auto existing = Chat('a', false);
  auto held = pool.Acquire(existing);
  QueuedRequest oldest(pool, LongInteractive('b'));
  oldest.WaitUntilQueued();
  QueuedRequest younger(pool, Chat('c', true));
  younger.WaitUntilQueued();
  std::this_thread::sleep_for(1050ms);

  held.reset();
  auto oldest_lease = oldest.Take();
  Expect(oldest_lease && oldest.PreferenceDistance() == 0, "an aged request takes the next eligible slot");
  oldest_lease.reset();
  const auto younger_lease = younger.Take();
  Expect(younger_lease && younger.PreferenceDistance() == 0, "a short request must wait behind an aged one");
}

void InteractivePreferenceAllowsTwoActiveLeases() {
  Pool pool(2, kTestKey);
  auto a = Chat('a', false);
  auto b = Chat('b', false);
  auto held_first = pool.Acquire(a);
  auto held_second = pool.Acquire(b);
  QueuedRequest first(pool, LongInteractive('c'));
  first.WaitUntilQueued();
  QueuedRequest second(pool, Chat('d', true));
  second.WaitUntilQueued();

  held_first.reset();
  held_second.reset();
  const auto first_lease = first.Take();
  const auto second_lease = second.Take();
  Expect(first_lease && second_lease, "the queue can use both slots at once");
}

void CancelingInteractiveHeadLeavesNextWaiterEligible() {
  Pool pool(1, kTestKey);
  auto existing = Chat('a', false);
  auto held = pool.Acquire(existing);
  QueuedRequest head(pool, LongInteractive('b'));
  head.WaitUntilQueued();
  QueuedRequest next(pool, Chat('c', true));
  next.WaitUntilQueued();

  head.Cancel();
  Expect(!head.Take(), "a canceled request leaves the interactive queue");
  held.reset();
  const auto next_lease = next.Take();
  Expect(next_lease && next.PreferenceDistance() == 0, "the next waiter is the head after cancellation");
}

void UnverifiedSchedulingFlagsAreIgnored() {
  Pool pool(2, kTestKey);
  auto forged = Chat('a', true);
  forged["__naim_kv_proof"] = std::string(64, '0');
  forged["__naim_interactive"] = true;
  forged["__naim_borrowed"] = true;
  auto ordinary = pool.Acquire(forged);
  Expect(ordinary && forged.at("__naim_interactive") == false &&
             forged.at("__naim_borrowed") == false,
         "a request with an invalid proof receives ordinary scheduling");
}

void SignedBackgroundBorrowsOnlyOnDemand() {
  auto pool = Timing::WithGrace(4, kTestKey, 5s);
  const auto ordinary = Chat('c', false);
  const auto newest_chat = Chat('b', true);
  auto oldest = Chat('a', true);
  auto newest = newest_chat;
  auto first = pool.Acquire(oldest);
  auto second = pool.Acquire(newest);
  first->Commit(20);
  first.reset();
  second->Commit(20);
  second.reset();

  const auto foreground = Probe(newest_chat, "hashes");
  const auto bulk = Probe(ordinary, "hashes");
  const auto bulk_legacy = Probe(ordinary, "prefixes");
  Expect(pool.Match(bulk).at("available") == 2 && pool.Match(bulk).at("reserved") == 2,
         "when ordinary capacity exists, no reservation is considered for lending");
  auto background = ordinary;
  background["__naim_borrowed"] = true;
  background["__naim_interactive"] = true;
  auto another = Chat('d', false);
  auto work = pool.Acquire(background);
  auto another_work = pool.Acquire(another);
  Expect(background.at("__naim_borrowed") == false &&
             background.at("__naim_interactive") == false,
         "ordinary background work cannot set either scheduling flag");
  Expect(pool.Match(bulk).at("available") == 0 && pool.Query(bulk_legacy)->at("free_slots") == 0 &&
             pool.Match(bulk).at("reserved") == 2,
         "both probes guard the reservation in the gap after an interactive burst");

  auto canceled = Chat('e', false);
  Expect(!pool.Acquire(canceled, [] { return true; }) &&
             pool.Match(bulk).at("reserved") == 2,
         "cancellation before acquiring an extra slot leaves reservations intact");

  auto repeat = newest_chat;
  repeat["__naim_borrowed"] = true;
  repeat["__naim_interactive"] = false;
  auto interactive = pool.Acquire(repeat);
  Expect(repeat.at("id_slot") == newest.at("id_slot") && repeat.at("cache_prompt") == true,
         "the next foreground request can use its existing warm slot");
  Expect(repeat.at("__naim_borrowed") == false && repeat.at("__naim_interactive") == true,
         "verified foreground gets interactive priority without a loan");
  Expect(pool.Match(bulk).at("available") == 0 &&
             pool.Query(bulk_legacy)->at("free_slots") == 0 &&
             pool.Match(bulk).at("reserved") == 2,
         "an active foreground lease prevents a background request from borrowing");
  interactive->Commit(20);
  interactive.reset();
  Expect(pool.Match(bulk).at("reserved") == 2 && pool.Match(bulk).at("available") == 1,
         "ending the foreground lease leaves both reservations until an actual background acquire");

  auto forged = Chat('e', false);
  forged["__naim_kv_proof"] = std::string(64, '0');
  auto invalid_probe = Probe(forged, "hashes");
  Expect(pool.Match(invalid_probe).is_null(), "a forged signer cannot probe reserved slots");
  int cancel_checks = 0;
  auto unverified = pool.Acquire(forged, [&] { return ++cancel_checks > 2; });
  Expect(!unverified && pool.Match(bulk).at("reserved") == 2,
         "an unverified background request cannot borrow a reservation");

  auto queued = Chat('e', false);
  queued["__naim_borrowed"] = false;
  queued["__naim_interactive"] = true;
  auto borrowed = pool.Acquire(queued);
  Expect(queued.at("id_slot") == oldest.at("id_slot") &&
             queued.at("cache_prompt") == false &&
             queued.at("__naim_borrowed") == true &&
             queued.at("__naim_interactive") == false &&
             pool.Match(bulk).at("reserved") == 2 && pool.Match(bulk).at("available") == 0,
         "a verified background acquire marks only its actual loan and cannot set interactive priority");
  Expect(pool.Match(foreground).at("available") == 1,
         "the retained reservation is immediately available to foreground work");
  borrowed->Commit(20);
  borrowed.reset();
  auto retried = Chat('e', false);
  auto next_borrow = pool.Acquire(retried);
  Expect(retried.at("id_slot") == oldest.at("id_slot") &&
             retried.at("cache_prompt") == true,
         "a completed loan keeps the newest interactive cache protected from the next loan");
  next_borrow.reset();
  Expect(pool.Match(bulk).at("reserved") == 2 && pool.Match(bulk).at("available") == 1,
         "a failed loan releases the slot without dropping its reservation");
  repeat = newest_chat;
  auto protected_lease = pool.Acquire(repeat);
  Expect(repeat.at("id_slot") == newest.at("id_slot") && repeat.at("cache_prompt") == true,
         "the retained reservation gives the interactive owner its original cache");
}

void BulkWaiterWakesAtGraceDeadline() {
  auto pool = Timing::WithGrace(4, kTestKey, 100ms);
  auto a = Chat('a', true);
  auto b = Chat('b', true);
  auto first = pool.Acquire(a);
  auto second = pool.Acquire(b);
  first->Commit();
  second->Commit();
  first.reset();
  second.reset();
  auto c = Chat('c', false);
  auto d = Chat('d', false);
  auto ordinary = pool.Acquire(c);
  auto other = pool.Acquire(d);
  auto e = Chat('e', false);
  auto future = std::async(std::launch::async, [&] { return pool.Acquire(e); });
  const bool ready = future.wait_for(2s) == std::future_status::ready;
  if (!ready) ordinary.reset();  // Wake the waiter so a test failure can exit.
  auto borrowed = future.get();
  Expect(ready && e.at("id_slot") == a.at("id_slot"),
         "bulk can borrow at the deadline without a release notification");
}

void BulkBacklogKeepsBothReservationsAfterBurst() {
  auto pool = Timing::WithGrace(4, kTestKey, 5s);
  auto a = Chat('a', true);
  auto b = Chat('b', true);
  auto first = pool.Acquire(a);
  auto second = pool.Acquire(b);
  first->Commit();
  second->Commit();
  first.reset();
  second.reset();
  auto c = Chat('c', false);
  auto d = Chat('d', false);
  auto ordinary = pool.Acquire(c);
  auto other = pool.Acquire(d);
  const auto bulk = Probe(Chat('e', false), "hashes");
  QueuedRequest canceled(pool, Chat('e', false));
  QueuedRequest waiting(pool, Chat('f', false));
  canceled.WaitUntilQueued();
  waiting.WaitUntilQueued();
  Timing::AgeBurst(pool, 6s);
  Expect(pool.Match(bulk).at("available") == 0,
         "two signed background waiters keep both reservations beyond the base grace");
  canceled.Cancel();
  Expect(!canceled.Take(), "cancellation leaves the background queue");
  const auto loan = waiting.Take();
  Expect(loan && waiting.payload.at("__naim_borrowed") == true,
         "one remaining signed background waiter can borrow after the base grace");
}

void ForegroundPriorityLeavesAnOrdinaryTurnForBackground() {
  Pool pool(1, kTestKey);
  auto existing = Chat('a', false);
  auto occupied = pool.Acquire(existing);
  QueuedRequest background(pool, Chat('b', false));
  background.WaitUntilQueued();
  for (int round = 0; round < 4; ++round) {
    QueuedRequest foreground(pool, Chat('c', true));
    foreground.WaitUntilQueued();
    occupied.reset();
    occupied = foreground.Take();
    Expect(occupied && foreground.payload.at("__naim_interactive") == true,
           "queued foreground gets an ordinary slot before background");
  }
  QueuedRequest foreground(pool, Chat('c', true));
  foreground.WaitUntilQueued();
  occupied.reset();
  const auto admitted = background.Take();
  Expect(admitted && background.payload.at("__naim_borrowed") == false,
         "the next ordinary grant goes to queued background after the priority budget");
}

void OnlyOneReservationCanBeBorrowed() {
  auto pool = Timing::WithGrace(6, kTestKey, 0ms);
  auto a = Chat('a', true);
  auto b = Chat('b', true);
  auto c = Chat('c', true);
  auto first = pool.Acquire(a);
  auto second = pool.Acquire(b);
  auto third = pool.Acquire(c);
  for (auto* lease : {&first, &second, &third}) {
    (*lease)->Commit();
    lease->reset();
  }
  auto d = Chat('d', false);
  auto e = Chat('e', false);
  auto f = Chat('f', false);
  auto ordinary = pool.Acquire(d);
  auto other = pool.Acquire(e);
  auto remaining = pool.Acquire(f);
  auto g = Chat('1', false);
  const auto bulk = Probe(g, "hashes");
  Expect(pool.Match(bulk).at("available") == 1,
         "the probe reports only one loan with several eligible reservations");
  auto borrowed = pool.Acquire(g);
  Expect(pool.Match(bulk).at("available") == 0,
         "a signed background request cannot take a second loan");
  ordinary.reset();
  auto cold = Chat('2', true);
  auto newcomer = pool.Acquire(cold);
  Expect(cold.at("id_slot") == d.at("id_slot"),
         "a cold foreground request prefers the empty ordinary slot");
  newcomer->Commit();
  newcomer.reset();
  Expect(pool.Match(bulk).at("available") == 0,
         "rotating a busy reservation cannot make a second loan available");
  borrowed.reset();
  Expect(pool.Match(bulk).at("available") == 1,
         "the rotated slot becomes ordinary capacity after the old loan ends");
}

void LateForegroundExtendsNextBurstProtection() {
  Pool pool(4, kTestKey);
  const auto prime = [&] {
    auto a = Chat('a', true);
    auto b = Chat('b', true);
    auto first = pool.Acquire(a);
    auto second = pool.Acquire(b);
    first->Commit();
    second->Commit();
  };
  Expect(Timing::ObserveAfterBurst(pool, 700ms) == 500ms,
         "a late arrival without a loan leaves the base grace in effect");
  prime();
  auto c = Chat('c', false);
  auto d = Chat('d', false);
  auto ordinary = pool.Acquire(c);
  auto other = pool.Acquire(d);
  auto e = Chat('e', false);
  const auto bulk = Probe(e, "hashes");
  Timing::AgeBurst(pool, 700ms);
  Expect(pool.Match(bulk).at("available") == 1, "the base grace has expired");
  auto loan = pool.Acquire(e);
  Expect(Timing::ObserveAfterBurst(pool, 700ms) == 825ms,
         "a late arrival during a loan extends the next grace");
  Expect(Timing::ObserveAfterBurst(pool, 980ms) == 1s,
         "adaptive grace cannot exceed twice the base grace");
  loan.reset();

  prime();
  Timing::AgeBurst(pool, 700ms);
  Expect(pool.Match(bulk).at("available") == 0,
         "the next burst keeps both reservations through the observed arrival");
  Expect(Timing::ObserveAfterBurst(pool, 700ms) == 1s,
         "a late arrival inside the extended window leaves it in place");
  Expect(Timing::ObserveAfterBurst(pool, 100ms) == 938ms,
         "an early arrival moves the window towards the base grace");
  Expect(Timing::ObserveAfterBurst(pool, 1500ms) == 500ms,
         "an arrival after a long gap restores the base grace");
}

void SingleReservationCannotBeBorrowed() {
  for (const int size : {1, 2}) {
    Pool pool(size, kTestKey);
    auto foreground = Chat('a', true);
    pool.Acquire(foreground)->Commit(20);
    const auto bulk = Probe(Chat('b', false), "hashes");
    Expect(pool.Match(bulk).at("available") == 1,
           "one ordinary slot is available in both small pool sizes");
    auto background = Chat('b', false);
    auto work = pool.Acquire(background);
    Expect(pool.Match(bulk).at("available") == 0 && pool.Match(bulk).at("reserved") == size - 1,
           "background pressure cannot consume the sole reservation");
  }
}

}  // namespace

int user_kv_reservation_demand_tests() {
  MeasuresOnlySlotWait();
  ShortInteractiveCanPassHeadOnlyOnce();
  AdjacentShortPromptsCanShareOneBoundedExtension(ShortBurstCase::normal);
  AdjacentShortPromptsCanShareOneBoundedExtension(ShortBurstCase::aged);
  AdjacentShortPromptsCanShareOneBoundedExtension(ShortBurstCase::canceled_successor);
  InterveningLongPromptPreventsShortBurstExtension();
  ShortPreferenceCanPassThreeLongWaiters();
  CancelingProtectedHeadPreservesOtherTurns();
  PreferenceCannotPassAnOlderPromptWithoutEnoughSavings();
  SimilarInteractivePromptsUseNormalAdmission();
  SameOwnerPrefixMakesAnInteractivePromptShorter();
  AgedInteractiveCannotBePassed();
  InteractivePreferenceAllowsTwoActiveLeases();
  CancelingInteractiveHeadLeavesNextWaiterEligible();
  UnverifiedSchedulingFlagsAreIgnored();
  SignedBackgroundBorrowsOnlyOnDemand();
  BulkWaiterWakesAtGraceDeadline();
  BulkBacklogKeepsBothReservationsAfterBurst();
  ForegroundPriorityLeavesAnOrdinaryTurnForBackground();
  OnlyOneReservationCanBeBorrowed();
  LateForegroundExtendsNextBurstProtection();
  SingleReservationCannotBeBorrowed();
  return 0;
}
