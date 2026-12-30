#include "naim/runtime/infer/runtime/llama_prompt_cache_policy.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <string_view>
#include <tuple>

#include "naim/runtime/infer/runtime/replica_affinity_router.h"

#include "naim/security/crypto_utils.h"
#include "naim/state/plane_runtime_token.h"

namespace naim::infer {

namespace {
constexpr std::size_t kMaxForegroundPriorityGrants = 4;
constexpr std::size_t kMinPromptPreferenceSavings = 1024;
constexpr std::size_t kPromptPreferenceLookahead = 3;
constexpr std::size_t kMinShortBurstWaiters = 4;
constexpr auto kMaxPromptPreferenceAge = std::chrono::seconds(1);
}

UserKvSlots::UserKvSlots(int count, std::string key)
    : UserKvSlots(count, std::move(key), std::chrono::milliseconds(500)) {}

UserKvSlots::UserKvSlots(int count, std::string key, std::chrono::milliseconds burst_grace)
    : slots_(std::max(1, count)),
      burst_grace_(std::max(burst_grace, std::chrono::milliseconds::zero())),
      next_burst_grace_(burst_grace_),
      key_(std::move(key)) {}

UserKvSlots::Lease::~Lease() {
  {
    std::lock_guard lock(pool_.mutex_);
    auto& slot = pool_.slots_[index_];
    if (complete_) {
      slot.scope = std::move(scope_);
      slot.prompt_tokens = prompt_tokens_;
    } else {
      slot.scope.clear();
      slot.prefixes.clear();
      slot.prompt_tokens = 0;
      if (!slot.borrowed) slot.reserved = false;
    }
    slot.busy_prefix_limit = 0;
    slot.used = ++pool_.clock_;
    slot.busy = false;
    slot.borrowed = false;
    if (interactive_) {
      slot.interactive_use = complete_ ? slot.used : 0;
      if (--pool_.active_interactive_ == 0 && pool_.interactive_burst_) {
        // Protect the short gap after overlapping interactive requests.
        pool_.burst_ended_at_ = Clock::now();
        pool_.interactive_burst_ = false;
      }
    }
  }
  pool_.available_.notify_all();
}

void UserKvSlots::ObserveInteractiveArrival(Clock::time_point now) {
  // The next lease protects the reserve until the request is complete.
  const auto ended = std::exchange(burst_ended_at_, Clock::time_point::min());
  if (ended == Clock::time_point::min() || now < ended) return;
  const auto elapsed = std::chrono::ceil<std::chrono::milliseconds>(now - ended);
  const auto limit = 2 * burst_grace_;
  if (elapsed > limit) {
    next_burst_grace_ = burst_grace_;
  } else if (elapsed <= burst_grace_) {
    next_burst_grace_ = std::max(burst_grace_, next_burst_grace_ - burst_grace_ / 8);
  } else if (std::any_of(slots_.begin(), slots_.end(),
                         [](const Slot& slot) { return slot.borrowed; })) {
    // A follow-up reached the worker after a loan started. Allow for
    // variation in its next arrival time without extending a long idle gap.
    next_burst_grace_ = std::clamp(elapsed + burst_grace_ / 4, next_burst_grace_, limit);
  }
}

std::string UserKvSlots::Scope(const nlohmann::ordered_json& payload, bool& interactive) const {
  std::string scope;
  const auto id = payload.find("__naim_kv_scope");
  const auto proof = payload.find("__naim_kv_proof");
  if (key_.size() == 64 && id != payload.end() && id->is_string() &&
      proof != payload.end() && proof->is_string() &&
      (!payload.contains("cache_prompt") || payload.at("cache_prompt") == true)) {
    const auto& value = id->get_ref<const std::string&>();
    if (value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos) {
      const auto& supplied = proof->get_ref<const std::string&>();
      interactive = naim::PlaneRuntimeTokenMatches(
          supplied, naim::ComputeHmacSha256Hex(key_, "interactive:" + value));
      if (interactive || naim::PlaneRuntimeTokenMatches(
          supplied, naim::ComputeHmacSha256Hex(key_, value))) scope = value;
    }
  }
  return scope;
}

const UserKvSlots::Slot* UserKvSlots::IdleReservationToKeep() const {
  const Slot* newest = nullptr;
  for (const auto& slot : slots_) {
    if (slot.borrowed) return nullptr;
    if (slot.busy) continue;
    if (!slot.reserved) return nullptr;
    if (!newest || slot.interactive_use > newest->interactive_use) newest = &slot;
  }
  return newest;
}

std::size_t UserKvSlots::MatchedPrefix(
    const Slot& slot, const std::string& scope,
    const std::vector<std::uint64_t>& hashes) {
  if (scope.empty() || slot.scope != scope) return 0;
  std::size_t matched = 0;
  for (const auto& point : slot.prefixes) {
    if (point.index >= hashes.size() || hashes[point.index] != point.hash ||
        (slot.busy && point.index >= slot.busy_prefix_limit)) break;
    matched = point.index + 1;
  }
  return matched;
}

std::size_t UserKvSlots::SelectEvictionSlot(bool reserved, const Slot* retained) const {
  // Compare only completed slots in the selected reservation tier. A
  // protected copy must not make an ordinary owner's last usable copy expendable.
  const auto eligible = [reserved, retained](const Slot& slot) {
    return !slot.busy && slot.reserved == reserved && &slot != retained;
  };
  const auto resident = [&](const Slot& slot) {
    return eligible(slot) && !slot.scope.empty() && !slot.prefixes.empty();
  };
  const auto completed_prefix = [](const Slot& slot) {
    const auto& last = slot.prefixes.back();
    return std::tuple{std::string_view(slot.scope), last.index, last.hash};
  };
  std::map<std::tuple<std::string_view, std::size_t, std::uint64_t>, std::size_t> copies;
  for (const auto& slot : slots_) {
    if (resident(slot)) ++copies[completed_prefix(slot)];
  }
  const auto duplicate = [&](const Slot& slot) {
    return resident(slot) && copies.at(completed_prefix(slot)) > 1;
  };
  const auto recently_reused = [&](const Slot& slot) {
    return resident(slot) && slot.reused && clock_ - slot.used < 2 * slots_.size();
  };

  std::vector<std::uint64_t> reused_at;
  for (const auto& slot : slots_) {
    if (recently_reused(slot) && !duplicate(slot)) reused_at.push_back(slot.used);
  }
  const auto budget = std::max<std::size_t>(1, slots_.size() / 3);
  std::uint64_t cutoff = 0;
  if (reused_at.size() > budget) {
    auto first = reused_at.end() - budget;
    std::nth_element(reused_at.begin(), first, reused_at.end());
    cutoff = *first;
  }
  const auto rank = [&](const Slot& slot) {
    const bool copy = duplicate(slot);
    const bool second_chance = !copy && recently_reused(slot) && slot.used >= cutoff;
    return std::tuple{!eligible(slot), !copy, second_chance, slot.used};
  };
  const auto selected = std::min_element(slots_.begin(), slots_.end(),
      [&](const Slot& a, const Slot& b) { return rank(a) < rank(b); });
  return static_cast<std::size_t>(selected - slots_.begin());
}

UserKvSlots::Selection UserKvSlots::Select(
    const std::string& scope, const std::vector<std::uint64_t>& prefixes,
    bool interactive, bool acquiring) const {
  Selection result{slots_.size()};
  using Rank = std::tuple<bool, bool, bool, std::size_t, std::uint64_t>;
  Rank best{};
  std::size_t candidates = 0;
  std::size_t withheld_ordinary = 0;
  bool ordinary_available = true;
  const bool background_turn = waiting_background_ != 0 &&
      foreground_priority_grants_ >= kMaxForegroundPriorityGrants;
  const auto interactive_waiters = waiting_interactive_.size();
  if ((!interactive && interactive_waiters != 0 && !background_turn) ||
      (interactive && background_turn)) {
    std::size_t idle_ordinary = 0;
    std::size_t idle_reserved = 0;
    for (const auto& slot : slots_) {
      if (slot.busy) continue;
      if (slot.reserved) ++idle_reserved;
      else ++idle_ordinary;
    }
    // Reserve ordinary slots only for queued requests that cannot use a reserve.
    const auto needed = interactive ? 1 :
        interactive_waiters - std::min(interactive_waiters, idle_reserved);
    withheld_ordinary = std::min(needed, idle_ordinary);
    ordinary_available = idle_ordinary > withheld_ordinary;
  }
  // Wait for bulk capacity before borrowing a reservation. The newest
  // reservation stays free for a verified interactive arrival. A probe
  // includes the signed caller that would join the queue.
  const auto signed_background = waiting_signed_background_ + (acquiring ? 0 : 1);
  const Slot* retained = !interactive && !scope.empty() && active_interactive_ == 0 &&
                                 interactive_waiters == 0 &&
                                 Clock::now() >= LendAfter(signed_background)
                             ? IdleReservationToKeep() : nullptr;
  for (std::size_t i = 0; i < slots_.size(); ++i) {
    const auto& s = slots_[i];
    if (s.busy) {
      ++result.busy;
      continue;
    }
    if (s.reserved && !interactive && (!retained || &s == retained)) continue;
    if (!s.reserved && !ordinary_available) continue;
    ++candidates;
    const bool warm = !scope.empty() && s.scope == scope;
    const auto matched = MatchedPrefix(s, scope, prefixes);
    // A shared header alone must not displace a recent conversation.
    // Prefer a partial match over an empty slot only when it covers at
    // least half of the shorter checkpoint chain. An extension counts
    // against the previous chain. Otherwise use the oldest idle slot.
    const auto resident = s.prefixes.empty() ? 0 : s.prefixes.back().index + 1;
    const auto shorter = std::min(resident, prefixes.size());
    const bool hit = warm && (prefixes.empty() ||
        (shorter != 0 && matched >= shorter / 2 + shorter % 2));
    const Rank rank{!hit, s.reserved && !hit, !s.scope.empty(),
                    hit ? prefixes.size() - matched : 0, hit ? clock_ - s.used : s.used};
    if (result.index == slots_.size() || rank < best) {
      best = rank;
      result.index = i;
      result.matched = hit ? matched : 0;
    }
  }
  // Warm and empty slots keep the normal fast path.
  if (acquiring && candidates > 1 && std::get<0>(best) && std::get<2>(best)) {
    result.index = SelectEvictionSlot(slots_[result.index].reserved, retained);
  }
  result.available = retained ? std::min<std::size_t>(1, candidates) :
      candidates - (ordinary_available ? withheld_ordinary : 0);
  return result;
}

nlohmann::json UserKvSlots::Match(const nlohmann::ordered_json& query) {
  bool interactive = false;
  const auto scope = Scope(query, interactive);
  if (scope.empty()) return nullptr;
  const auto& hashes = query.at("hashes");
  if (!hashes.is_array() || hashes.size() > ReplicaAffinityRouter::kMaxProbePoints)
    return nullptr;
  const auto prefixes = hashes.get<std::vector<std::uint64_t>>();
  const std::lock_guard lock(mutex_);
  const auto choice = Select(scope, prefixes, interactive);
  const auto reserved = std::count_if(slots_.begin(), slots_.end(),
                                      [](const auto& slot) { return slot.reserved; });
  return {{"interactive", interactive}, {"reserved", reserved},
          {"matched", choice.matched}, {"busy", choice.busy},
          {"available", choice.available}, {"slots", slots_.size()}};
}

std::optional<nlohmann::json> UserKvSlots::Query(const nlohmann::ordered_json& query) {
  if (!query.is_object()) return std::nullopt;
  bool interactive = false;
  const auto scope = Scope(query, interactive);
  const auto hashes = query.find("prefixes");
  if (scope.empty() || hashes == query.end() || !hashes->is_array() ||
      hashes->size() > ReplicaAffinityRouter::kMaxProbePoints ||
      !std::all_of(hashes->begin(), hashes->end(), [](const auto& hash) {
        return hash.is_number_unsigned();
      })) {
    return std::nullopt;
  }
  const auto prefixes = hashes->get<std::vector<std::uint64_t>>();
  const std::lock_guard lock(mutex_);
  const auto choice = Select(scope, prefixes, interactive);
  const auto measured = choice.matched > 0 ? slots_[choice.index].prompt_tokens : 0;
  // The legacy probe may report a busy slot's previously confirmed prefix.
  // Never count tokens from the in-flight portion of the request.
  std::size_t busy_match = 0;
  for (const auto& slot : slots_) {
    if (slot.busy && slot.prompt_tokens > 0) {
      busy_match = std::max(busy_match, MatchedPrefix(slot, scope, prefixes));
    }
  }
  return nlohmann::json{{"free_slots", choice.available},
                        {"warm_prefix_count", choice.matched},
                        {"busy_prefix_count", busy_match},
                        {"previous_prompt_tokens", measured}};
}

struct UserKvSlots::Waiter {
  UserKvSlots& pool;
  const bool interactive;
  const bool signed_background;
  const std::string& scope;
  const std::vector<std::uint64_t>& prefixes;
  const std::vector<std::size_t>& offsets;
  const Clock::time_point queued_at = Clock::now();
  WaiterQueue::iterator position{};
  bool overtaken = false;
  bool allow_short_extension = false;

  Waiter(UserKvSlots& pool, bool interactive, const std::string& scope,
         const std::vector<std::uint64_t>& prefixes, const std::vector<std::size_t>& offsets)
      : pool(pool), interactive(interactive), signed_background(!interactive && !scope.empty()),
        scope(scope), prefixes(prefixes), offsets(offsets) {
    if (interactive) {
      position = pool.waiting_interactive_.insert(pool.waiting_interactive_.end(), this);
    } else {
      ++pool.waiting_background_;
      if (signed_background) ++pool.waiting_signed_background_;
    }
  }

  Waiter(const Waiter&) = delete;
  Waiter& operator=(const Waiter&) = delete;

  ~Waiter() {
    if (interactive) {
      pool.waiting_interactive_.erase(position);
    } else {
      if (--pool.waiting_background_ == 0) pool.foreground_priority_grants_ = 0;
      if (signed_background) --pool.waiting_signed_background_;
    }
    // A grant can leave more free slots. Cancellation can expose a new head.
    if (!pool.waiting_interactive_.empty() || pool.waiting_background_ != 0) {
      pool.available_.notify_all();
    }
  }

  std::size_t UncachedBytes(std::size_t matched) const {
    if (offsets.empty()) return 0;
    return offsets.back() - (matched == 0 ? 0 : offsets[matched - 1]);
  }
};

std::unique_ptr<UserKvSlots::Lease> UserKvSlots::Acquire(
    nlohmann::ordered_json& payload, const std::function<bool()>& canceled,
    double* queue_ms, std::size_t* preference_distance, bool* burst_extension) {
  const auto arrived = Clock::now();
  bool interactive = false;
  auto scope = Scope(payload, interactive);
  std::vector<std::uint64_t> prefixes;
  std::vector<std::size_t> offsets;
  std::vector<PrefixCheckpoint> checkpoints;
  if (!scope.empty() && payload.contains("messages")) {
    prefixes = ReplicaAffinityRouter{}.PrefixHashes(payload.dump(), interactive ? &offsets : nullptr);
    constexpr std::size_t max_points = 1024;
    constexpr std::size_t dense_points = max_points / 2;
    checkpoints.reserve(std::min(prefixes.size(), max_points));
    const auto dense = prefixes.size() <= max_points ? prefixes.size() : dense_points;
    for (std::size_t i = 0; i < dense; ++i) {
      checkpoints.push_back({i, prefixes[i]});
    }
    // Keep dense early points and sample the rest at evenly spaced positions.
    // The last sample is always the last prefix, including a partial interval.
    const auto remaining = prefixes.size() - dense;
    constexpr auto tail_budget = max_points - dense_points;
    const auto stride = remaining / tail_budget + (remaining % tail_budget != 0);
    for (std::size_t i = dense; i < prefixes.size();) {
      i += std::min(stride, prefixes.size() - i);
      checkpoints.push_back({i - 1, prefixes[i - 1]});
    }
  }
  payload.erase("__naim_kv_scope");
  payload.erase("__naim_kv_proof");
  payload["n_cache_reuse"] = 0;
  std::unique_lock lock(mutex_);
  Waiter waiter(*this, interactive, scope, prefixes, offsets);
  Selection choice{slots_.size()};
  auto preferred = waiting_interactive_.end();
  bool arm_short_extension = false;
  bool used_short_extension = false;
  auto preference_deadline = Clock::time_point::max();
  const auto free_slot = [&](Clock::time_point now) {
    choice = Select(scope, prefixes, interactive, true);
    if (choice.available == 0) return false;
    // If several slots are free, a grant still leaves capacity for the head.
    if (!interactive || choice.available > 1 || waiting_interactive_.size() == 1) return true;
    const auto head_it = waiting_interactive_.begin();
    auto* head = *head_it;
    const auto age_limit = head->queued_at + kMaxPromptPreferenceAge;
    if (now >= age_limit || (head->overtaken && !head->allow_short_extension)) return &waiter == head;
    if (head->offsets.empty()) return !head->overtaken || &waiter == head;
    const auto remaining = [&](const Waiter& queued) {
      if (&queued == &waiter) return queued.UncachedBytes(choice.matched);
      const auto owner_resident = std::any_of(slots_.begin(), slots_.end(), [&](const Slot& slot) {
        return !slot.busy && slot.scope == queued.scope;
      });
      const auto matched = owner_resident ? Select(queued.scope, queued.prefixes, true).matched : 0;
      return queued.UncachedBytes(matched);
    };
    const auto substantial_savings = [](std::size_t bytes, std::size_t older_bytes) {
      return bytes <= older_bytes / 2 && older_bytes - bytes >= kMinPromptPreferenceSavings;
    };
    auto smallest_older = remaining(*head);
    auto next = std::next(head_it);
    const auto lookahead = head->overtaken ? 1 : kPromptPreferenceLookahead;
    for (std::size_t examined = 0; examined < lookahead && next != waiting_interactive_.end() &&
         smallest_older >= kMinPromptPreferenceSavings; ++examined, ++next) {
      if ((*next)->offsets.empty()) break;
      const auto bytes = remaining(**next);
      // A preference must save substantial work against every request it crosses.
      if (substantial_savings(bytes, smallest_older)) {
        if (&waiter != *next) {
          preference_deadline = age_limit;
          return false;
        }
        preferred = next;
        used_short_extension = head->overtaken;
        if (!used_short_extension && examined == 0 &&
            waiting_interactive_.size() >= kMinShortBurstWaiters) {
          const auto& following = **std::next(next);
          arm_short_extension = !following.offsets.empty() &&
              substantial_savings(remaining(following), smallest_older);
        }
        return true;
      }
      smallest_older = std::min(smallest_older, bytes);
    }
    return !head->overtaken || &waiter == head;
  };
  std::optional<Clock::time_point> first_wait;
  while (true) {
    if (canceled && canceled()) return nullptr;
    const auto now = Clock::now();
    preference_deadline = Clock::time_point::max();
    if (free_slot(now)) {
      if (canceled && canceled()) {
        available_.notify_all();
        return nullptr;
      }
      break;
    }
    if (queue_ms != nullptr && !first_wait) first_wait = Clock::now();
    // Socket shutdown cannot signal available_. The lending deadline can
    // also expire without any lease ending.
    auto wake = canceled ? std::min(now + std::chrono::milliseconds(25), preference_deadline)
                         : preference_deadline;
    const auto lend_after = LendAfter(waiting_signed_background_);
    if (waiter.signed_background && lend_after > now) {
      wake = std::min(wake, lend_after);
    }
    if (wake == Clock::time_point::max()) {
      available_.wait(lock);
    } else {
      available_.wait_until(lock, wake);
    }
  }
  if (queue_ms != nullptr) {
    *queue_ms = first_wait
                    ? std::chrono::duration<double, std::milli>(Clock::now() - *first_wait).count()
                    : 0.0;
  }
  const auto index = choice.index;
  auto slot = slots_.begin() + index;
  const bool borrowed = !interactive && slot->reserved;
  // Overwrite any caller value, including for unscoped and cache-off requests.
  payload["__naim_interactive"] = interactive;
  payload["__naim_borrowed"] = borrowed;
  payload["id_slot"] = index;
  payload["cache_prompt"] = !scope.empty() && slot->scope == scope;
  auto lease = std::unique_ptr<Lease>(new Lease(*this, index, std::move(scope), interactive));
  if (interactive) {
    if (active_interactive_ == 0) ObserveInteractiveArrival(arrived);
    if (++active_interactive_ > 1) interactive_burst_ = true;
    if (!slot->reserved && waiting_background_ != 0 &&
        foreground_priority_grants_ < kMaxForegroundPriorityGrants) {
      ++foreground_priority_grants_;
    }
  } else if (!borrowed) {
    foreground_priority_grants_ = 0;
  }
  slot->borrowed = borrowed;
  if (slot->borrowed) slot->interactive_use = 0;
  // Reserve at most half the pool. Rotate the oldest reservation when
  // another interactive dialog arrives. Even a full pool can run bulk work.
  if (slots_.size() > 1 && interactive && !slot->reserved) {
    auto oldest = slots_.end();
    std::size_t reserved = 0;
    for (auto it = slots_.begin(); it != slots_.end(); ++it) {
      if (!it->reserved) continue;
      ++reserved;
      if (oldest == slots_.end() ||
          std::tuple{!it->borrowed, it->interactive_use} <
              std::tuple{!oldest->borrowed, oldest->interactive_use}) oldest = it;
    }
    if (reserved >= slots_.size() / 2) oldest->reserved = false;
    slot->reserved = true;
  }
  slot->reused = choice.matched > prefixes.size() / 2;
  slot->busy_prefix_limit = choice.matched;
  if (choice.matched == 0) slot->scope.clear();
  slot->prefixes = std::move(checkpoints);
  slot->busy = true;
  std::size_t distance = 0;
  if (preferred != waiting_interactive_.end()) {
    // Every crossed waiter keeps its turn even if an older waiter cancels.
    for (auto older = waiting_interactive_.begin(); older != preferred; ++older) {
      (*older)->overtaken = true;
      (*older)->allow_short_extension = arm_short_extension;
      ++distance;
    }
  }
  if (preference_distance != nullptr) *preference_distance = distance;
  if (burst_extension != nullptr) *burst_extension = used_short_extension;
  return lease;
}

std::vector<std::string> LlamaPromptCachePolicy::LaunchArgs(
    const RuntimeConfig& config) const {
  if (config.protected_plane && config.enable_prefix_caching) {
    // No host cache, cross-slot donor or shifted KV in an isolated runtime.
    // Keep a checkpoint after a stable user context even when the next
    // user message is closer than the server default of 8192 tokens.
    return {"--no-cache-prompt", "--cache-ram", "0", "--no-cache-idle-slots",
            "--no-kv-unified", "--cache-reuse", "0", "--checkpoint-min-step", "16"};
  }
  if (config.enable_prefix_caching) {
    // Keep an exact token prefix. Never shift a matching fragment across
    // different context. A single slot has no idle peer to spill to RAM.
    std::vector<std::string> args{"--cache-prompt", "--cache-reuse", "0"};
    if (config.max_num_seqs <= 1) args.emplace_back("--no-cache-idle-slots");
    return args;
  }
  // --cache-ram 0 also stops the save of idle slots to host memory.
  return {"--no-cache-prompt", "--cache-ram", "0"};
}

void LlamaPromptCachePolicy::ApplyToRequest(
    const RuntimeConfig& config, nlohmann::ordered_json* payload) const {
  if (config.runtime_engine == "llama.cpp" && !config.enable_prefix_caching) {
    (*payload)["cache_prompt"] = false;
  }
}

}  // namespace naim::infer
