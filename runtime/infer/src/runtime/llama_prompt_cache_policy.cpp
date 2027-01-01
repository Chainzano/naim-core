#include "naim/runtime/infer/runtime/llama_prompt_cache_policy.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <string_view>
#include <tuple>

#include "naim/runtime/infer/runtime/replica_affinity_router.h"

#include "naim/security/crypto_utils.h"
#include "naim/state/plane_runtime_token.h"

namespace naim::infer {

namespace {

bool IsShortRequest(const nlohmann::ordered_json& payload, std::size_t request_bytes) {
  if (request_bytes == 0 || request_bytes > 1024 ||
      payload.contains("n_predict") || payload.contains("chat_template")) {
    return false;
  }
  const auto messages = payload.find("messages");
  if (messages == payload.end() || !messages->is_array() || messages->empty()) return false;
  const auto max_tokens = payload.find("max_tokens");
  const auto max_completion_tokens = payload.find("max_completion_tokens");
  if (max_tokens != payload.end() && max_completion_tokens != payload.end()) return false;
  const auto output = max_tokens != payload.end() ? max_tokens : max_completion_tokens;
  if (output == payload.end() || !output->is_number_integer() ||
      (!output->is_number_unsigned() && output->get<std::int64_t>() <= 0)) {
    return false;
  }
  const auto limit = output->get<std::uint64_t>();
  const auto single = [&](const char* key) {
    const auto count = payload.find(key);
    return count == payload.end() ||
        (count->is_number_integer() && count->get<std::uint64_t>() == 1);
  };
  return limit > 0 && limit <= 128 && single("n") && single("n_cmpl");
}

}  // namespace

UserKvSlots::UserKvSlots(int count, std::string key)
    : slots_(std::max(1, count)), key_(std::move(key)) {}

UserKvSlots::Lease::~Lease() {
  const std::lock_guard lock(pool_.mutex_);
  auto& slot = pool_.slots_[index_];
  if (complete_) {
    slot.scope = std::move(scope_);
    slot.prompt_tokens = prompt_tokens_;
  } else {
    slot.scope.clear();
    slot.prefixes.clear();
    slot.prompt_tokens = 0;
    slot.reserved = false;
  }
  slot.busy_prefix_limit = 0;
  slot.used = ++pool_.clock_;
  slot.busy = false;
  if (heavy_) pool_.heavy_background_active_ = false;
  pool_.WakeSlotWaiters();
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

std::size_t UserKvSlots::SelectEvictionSlot(bool reserved) const {
  // Compare only completed slots in the selected reservation tier. A
  // protected copy must not make an ordinary owner's last usable copy expendable.
  const auto eligible = [reserved](const Slot& slot) {
    return !slot.busy && slot.reserved == reserved;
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
    bool interactive, bool rank_eviction) const {
  Selection result{slots_.size()};
  using Rank = std::tuple<bool, bool, bool, std::size_t, std::uint64_t>;
  Rank best{};
  for (std::size_t i = 0; i < slots_.size(); ++i) {
    const auto& s = slots_[i];
    if (s.busy) {
      ++result.busy;
      continue;
    }
    // A background task can share the entire user prefix. It still must
    // use a bulk slot so the next short request can run immediately.
    if (s.reserved && !interactive) continue;
    ++result.available;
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
  if (rank_eviction && result.available > 1 && std::get<0>(best) && std::get<2>(best)) {
    result.index = SelectEvictionSlot(slots_[result.index].reserved);
  }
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
          {"available", choice.available}, {"slots", slots_.size()},
          {"heavy_background", heavy_background_active_}};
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

std::unique_ptr<UserKvSlots::Lease> UserKvSlots::Acquire(
    nlohmann::ordered_json& payload, const std::function<bool()>& canceled,
    std::size_t request_bytes, std::optional<std::int64_t> counted_prompt_tokens) {
  bool interactive = false;
  auto scope = Scope(payload, interactive);
  // A reserved KV slot cannot reserve GPU compute. Admit at most one long
  // background prompt to this engine, including before its first KV batch.
  const bool heavy = !interactive && (counted_prompt_tokens
      ? *counted_prompt_tokens >= kHeavyBackgroundPromptTokens
      : request_bytes >= kHeavyBackgroundPromptBytes);
  std::vector<std::uint64_t> prefixes;
  std::vector<PrefixCheckpoint> checkpoints;
  if (!scope.empty() && payload.contains("messages")) {
    prefixes = ReplicaAffinityRouter{}.PrefixHashes(payload.dump());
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
  const bool waiting_heavy = heavy && std::any_of(regular_waiters_.begin(), regular_waiters_.end(),
      [](const Waiter& waiter) { return waiter.heavy; });
  if (!priority_active_ && !waiting_heavy && HasFreeSlot(interactive, heavy)) {
    if (canceled && canceled()) {
      WakeSlotWaiters();
      return nullptr;
    }
  } else if (!WaitForQueuedSlot(lock, !heavy && IsShortRequest(payload, request_bytes),
                                interactive, heavy, canceled)) {
    return nullptr;
  }
  const auto choice = Select(scope, prefixes, interactive, true);
  const auto index = choice.index;
  auto slot = slots_.begin() + index;
  // Overwrite any caller value, including for unscoped and cache-off requests.
  payload["__naim_interactive"] = interactive;
  payload["id_slot"] = index;
  payload["cache_prompt"] = !scope.empty() && slot->scope == scope;
  auto lease = std::unique_ptr<Lease>(new Lease(*this, index, std::move(scope), heavy));
  // Reserve at most half the pool. Rotate the oldest reservation when
  // another interactive dialog arrives. Even a full pool can run bulk work.
  bool released_reservation = false;
  if (slots_.size() > 1 && interactive && !slot->reserved) {
    auto oldest = slots_.end();
    std::size_t reserved = 0;
    for (auto it = slots_.begin(); it != slots_.end(); ++it) {
      if (!it->reserved) continue;
      ++reserved;
      if (oldest == slots_.end() || it->used < oldest->used) oldest = it;
    }
    if (reserved >= slots_.size() / 2) {
      oldest->reserved = false;
      released_reservation = !oldest->busy;
    }
    slot->reserved = true;
  }
  slot->reused = choice.matched > prefixes.size() / 2;
  slot->busy_prefix_limit = choice.matched;
  if (choice.matched == 0) slot->scope.clear();
  slot->prefixes = std::move(checkpoints);
  slot->busy = true;
  if (heavy) heavy_background_active_ = true;
  if (released_reservation) WakeSlotWaiters();
  return lease;
}

bool UserKvSlots::HasFreeSlot(bool interactive, bool heavy) const {
  if (heavy && heavy_background_active_) return false;
  return std::any_of(slots_.begin(), slots_.end(), [interactive](const Slot& slot) {
    return !slot.busy && (interactive || !slot.reserved);
  });
}

void UserKvSlots::UpdateQueuePriority() {
  const bool mixed = !short_waiters_.empty() && !regular_waiters_.empty();
  const bool deep = short_waiters_.size() + regular_waiters_.size() > slots_.size();
  if (regular_waiters_.empty()) short_bypasses_ = 0;
  // Start priority only under deep mixed pressure. Keep it through a mixed
  // tail and keep earned regular turns when short arrivals come one at a time.
  if (slots_.size() >= 2 && deep && mixed) priority_active_ = true;
  else if (!deep && !mixed && short_bypasses_ == 0) priority_active_ = false;
}

void UserKvSlots::WakeSlotWaiters() {
  // Wake the chosen waiter in a priority queue or when only an interactive
  // request can use the slot. Outside those cases any waiter can claim it.
  const bool heavy_waiting = std::any_of(regular_waiters_.begin(), regular_waiters_.end(),
      [](const Waiter& waiter) { return waiter.heavy; });
  if (priority_active_ || heavy_waiting || !HasFreeSlot(false)) {
    available_.notify_all();
  } else {
    available_.notify_one();
  }
}

bool UserKvSlots::WaitForQueuedSlot(std::unique_lock<std::mutex>& lock, bool short_request,
                                   bool interactive, bool heavy,
                                   const std::function<bool()>& canceled) {
  auto& waiters = short_request ? short_waiters_ : regular_waiters_;
  const auto waiter = waiters.emplace(waiters.end(), Waiter{interactive, heavy});
  UpdateQueuePriority();
  const auto remove = [&] {
    waiters.erase(waiter);
    UpdateQueuePriority();
    if (HasFreeSlot(true)) WakeSlotWaiters();
  };
  try {
    while (true) {
      if (canceled && canceled()) {
        remove();
        return false;
      }
      const bool bulk_slot = HasFreeSlot(false);
      if (HasFreeSlot(interactive, heavy)) {
        const auto first_heavy = [&] {
          return !heavy || waiter == std::find_if(waiters.begin(), waiters.end(),
              [](const Waiter& next) { return next.heavy; });
        };
        if (!priority_active_ && first_heavy()) break;
        // A waiter may use only an eligible slot. Keep FIFO among eligible
        // requests within a class and the regular turn after two short grants.
        const auto eligible = [bulk_slot, this](const Waiter& value) {
          return (bulk_slot || value.interactive) &&
                 (!value.heavy || !heavy_background_active_);
        };
        const auto short_next = std::find_if(short_waiters_.begin(), short_waiters_.end(), eligible);
        const auto regular_next =
            std::find_if(regular_waiters_.begin(), regular_waiters_.end(), eligible);
        const bool choose_short = short_next != short_waiters_.end() &&
            (regular_next == regular_waiters_.end() || short_bypasses_ < 2);
        if (priority_active_ && choose_short == short_request &&
            waiter == (short_request ? short_next : regular_next)) break;
      }
      // Socket shutdown cannot signal this condition variable.
      if (canceled) available_.wait_for(lock, std::chrono::milliseconds(25));
      else available_.wait(lock);
    }
  } catch (...) {
    remove();
    throw;
  }
  if (!short_request || regular_waiters_.empty()) short_bypasses_ = 0;
  else if (priority_active_ && short_bypasses_ < 2) ++short_bypasses_;
  remove();
  return true;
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
