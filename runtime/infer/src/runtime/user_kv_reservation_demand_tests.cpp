#include "naim/runtime/infer/runtime/llama_prompt_cache_policy.h"

#include <stdexcept>
#include <string>
#include <string_view>

#include "naim/runtime/infer/runtime/replica_affinity_router.h"
#include "naim/security/crypto_utils.h"

namespace {

using Json = nlohmann::ordered_json;
using Pool = naim::infer::UserKvSlots;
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

void SignedBackgroundBorrowsOnlyOnDemand() {
  Pool pool(4, kTestKey);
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
  auto repeat = newest_chat;
  pool.Acquire(repeat)->Commit(20);
  Expect(repeat.at("id_slot") == newest.at("id_slot") && repeat.at("cache_prompt") == true &&
             pool.Match(foreground).at("reserved") == 2,
         "interactive-only traffic retains both reservations and the existing warm selection");

  const auto bulk = Probe(ordinary, "hashes");
  const auto bulk_legacy = Probe(ordinary, "prefixes");
  Expect(pool.Match(bulk).at("available") == 2 && pool.Match(bulk).at("reserved") == 2,
         "when ordinary capacity exists, no reservation is considered for lending");
  auto background = ordinary;
  auto another = Chat('d', false);
  auto work = pool.Acquire(background);
  auto another_work = pool.Acquire(another);
  Expect(pool.Match(bulk).at("available") == 1 && pool.Query(bulk_legacy)->at("free_slots") == 1 &&
             pool.Match(bulk).at("reserved") == 2,
         "both probes report one lendable slot without releasing it");

  auto canceled = Chat('e', false);
  Expect(!pool.Acquire(canceled, [] { return true; }) &&
             pool.Match(bulk).at("reserved") == 2,
         "cancellation before acquiring an extra slot leaves reservations intact");

  repeat = newest_chat;
  auto interactive = pool.Acquire(repeat);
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
  auto borrowed = pool.Acquire(queued);
  Expect(queued.at("id_slot") == oldest.at("id_slot") &&
             queued.at("cache_prompt") == false &&
             pool.Match(bulk).at("reserved") == 1 && pool.Match(bulk).at("available") == 0,
         "a verified background acquire borrows only the older reservation without cross-owner reuse");
  Expect(pool.Match(foreground).at("available") == 1,
         "the retained reservation is immediately available to foreground work");
  repeat = newest_chat;
  auto protected_lease = pool.Acquire(repeat);
  Expect(repeat.at("id_slot") == newest.at("id_slot") && repeat.at("cache_prompt") == true,
         "the retained reservation gives the interactive owner its original cache");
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
  SignedBackgroundBorrowsOnlyOnDemand();
  SingleReservationCannotBeBorrowed();
  return 0;
}
