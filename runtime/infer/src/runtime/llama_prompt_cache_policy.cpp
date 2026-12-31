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
  bool prioritize;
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
    }
    slot.used = ++pool_.clock_;
    slot.busy = false;
    prioritize = pool_.priority_active_;
  }
  pool_.WakeSlotWaiters(prioritize);
}

std::string UserKvSlots::VerifiedScope(const nlohmann::ordered_json& payload) const {
  if (!payload.is_object() || key_.size() != 64) return {};
  const auto id = payload.find("__naim_kv_scope");
  const auto proof = payload.find("__naim_kv_proof");
  if (id == payload.end() || !id->is_string() || proof == payload.end() ||
      !proof->is_string() ||
      (payload.contains("cache_prompt") && payload.at("cache_prompt") != true)) {
    return {};
  }
  const auto& value = id->get_ref<const std::string&>();
  const auto& signature = proof->get_ref<const std::string&>();
  if (value.size() != 64 || signature.size() != 64 ||
      value.find_first_not_of("0123456789abcdef") != std::string::npos ||
      !naim::PlaneRuntimeTokenMatches(signature, naim::ComputeHmacSha256Hex(key_, value))) {
    return {};
  }
  return value;
}

std::size_t UserKvSlots::MatchedPrefix(
    const Slot& slot, const std::string& scope,
    const std::vector<std::uint64_t>& prefixes) {
  if (scope.empty() || slot.scope != scope) return 0;
  std::size_t matched = 0;
  for (const auto& point : slot.prefixes) {
    if (point.index >= prefixes.size() || prefixes[point.index] != point.hash ||
        (slot.busy && point.index >= slot.busy_prefix_limit)) {
      break;
    }
    matched = point.index + 1;
  }
  return matched;
}

std::optional<nlohmann::json> UserKvSlots::Query(const nlohmann::ordered_json& query) {
  const auto scope = VerifiedScope(query);
  if (scope.empty()) return std::nullopt;
  const auto checkpoints = query.find("prefixes");
  if (checkpoints == query.end() || !checkpoints->is_array() ||
      checkpoints->size() > 1024) {
    return std::nullopt;
  }
  std::vector<std::uint64_t> prefixes;
  prefixes.reserve(checkpoints->size());
  for (const auto& checkpoint : *checkpoints) {
    if (!checkpoint.is_number_unsigned()) return std::nullopt;
    prefixes.push_back(checkpoint.get<std::uint64_t>());
  }
  const std::lock_guard lock(mutex_);
  int free_slots = 0;
  std::size_t warm = 0;
  std::size_t busy_warm = 0;
  std::int64_t measured = 0;
  for (const auto& slot : slots_) {
    const auto matched = slot.prompt_tokens > 0 ? MatchedPrefix(slot, scope, prefixes) : 0;
    if (slot.busy) {
      busy_warm = std::max(busy_warm, matched);
      continue;
    }
    ++free_slots;
    if (matched > warm) {
      warm = matched;
      measured = slot.prompt_tokens;
    }
  }
  return nlohmann::json{{"free_slots", free_slots},
                        {"warm_prefix_count", warm},
                        {"busy_prefix_count", busy_warm},
                        {"previous_prompt_tokens", measured}};
}

std::unique_ptr<UserKvSlots::Lease> UserKvSlots::Acquire(
    nlohmann::ordered_json& payload, const std::function<bool()>& canceled,
    std::size_t request_bytes) {
  std::string scope = VerifiedScope(payload);
  // Hints only. The signed scope and llama-server token comparison
  // remain mandatory. Never store prompt text in the slot selector.
  std::vector<std::uint64_t> prefixes;
  std::vector<PrefixCheckpoint> checkpoints;
  if (!scope.empty() && payload.contains("messages")) {
    const auto points = ReplicaAffinityRouter{}.PrefixPointsFromJson(payload);
    prefixes.reserve(points.size());
    for (const auto& point : points) prefixes.push_back(point.hash);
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
  if (!priority_active_ && HasFreeSlot()) {
    if (canceled && canceled()) {
      WakeSlotWaiters(false);
      return nullptr;
    }
  } else if (!WaitForQueuedSlot(lock, IsShortRequest(payload, request_bytes), canceled)) {
    return nullptr;
  }
  // Warm and empty slots outrank eviction candidates. Compute each free
  // slot's prefix match once and count copies only when eviction is needed.
  Slot* warm = nullptr;
  Slot* empty = nullptr;
  Slot* only_free = nullptr;
  std::size_t free_count = 0;
  std::size_t matched = 0;
  for (auto& candidate : slots_) {
    if (candidate.busy) continue;
    only_free = &candidate;
    ++free_count;
    if (candidate.scope.empty()) {
      if (!empty || candidate.used < empty->used) empty = &candidate;
      continue;
    }
    if (candidate.scope != scope) continue;
    const auto count = MatchedPrefix(candidate, scope, prefixes);
    if (!prefixes.empty() && count == 0) continue;
    if (!warm || count > matched ||
        (count == matched && clock_ - candidate.used < clock_ - warm->used)) {
      warm = &candidate;
      matched = count;
    }
  }

  auto* slot = warm ? warm : empty;
  if (!slot) slot = free_count == 1 ? only_free : &SelectEvictionSlot();
  const auto index = static_cast<std::size_t>(slot - slots_.data());
  payload["id_slot"] = index;
  payload["cache_prompt"] = !scope.empty() && slot->scope == scope;
  slot->reused = matched > prefixes.size() / 2;
  slot->busy_prefix_limit = matched;
  auto lease = std::unique_ptr<Lease>(new Lease(*this, index, std::move(scope)));
  if (matched == 0) slot->scope.clear();
  slot->prefixes = std::move(checkpoints);
  slot->busy = true;
  return lease;
}

bool UserKvSlots::HasFreeSlot() const {
  return std::any_of(slots_.begin(), slots_.end(), [](const Slot& slot) { return !slot.busy; });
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

void UserKvSlots::WakeSlotWaiters(bool prioritize) {
  // During priority arbitration only the selected waiter can claim a slot.
  if (prioritize) available_.notify_all();
  else available_.notify_one();
}

bool UserKvSlots::WaitForQueuedSlot(std::unique_lock<std::mutex>& lock, bool short_request,
                                   const std::function<bool()>& canceled) {
  auto& waiters = short_request ? short_waiters_ : regular_waiters_;
  const auto waiter = waiters.emplace(waiters.end());
  UpdateQueuePriority();
  const auto remove = [&] {
    waiters.erase(waiter);
    UpdateQueuePriority();
    if (HasFreeSlot()) WakeSlotWaiters(priority_active_);
  };
  try {
    while (true) {
      if (canceled && canceled()) {
        remove();
        return false;
      }
      // Serve requests in arrival order within each class. When regular
      // requests are waiting, at most two short grants can precede one.
      const bool choose_short = !short_waiters_.empty() &&
          (regular_waiters_.empty() || short_bypasses_ < 2);
      if (HasFreeSlot() && (!priority_active_ ||
          (choose_short == short_request && waiter == waiters.begin()))) break;
      // Socket shutdown cannot signal this condition variable.
      if (canceled) available_.wait_for(lock, std::chrono::milliseconds(25));
      else available_.wait(lock);
    }
  } catch (...) {
    remove();
    throw;
  }
  if (!short_request || regular_waiters_.empty()) short_bypasses_ = 0;
  else if (priority_active_) ++short_bypasses_;
  remove();
  return true;
}

UserKvSlots::Slot& UserKvSlots::SelectEvictionSlot() {
  // Only free, completed slots can guarantee a second copy. Recompute
  // duplicate counts before eviction so a surviving copy keeps its real age.
  const auto completed_prefix = [](const Slot& slot) {
    const auto& last = slot.prefixes.back();
    return std::tuple{std::string_view(slot.scope), last.index, last.hash};
  };
  std::map<std::tuple<std::string_view, std::size_t, std::uint64_t>, std::size_t>
      copies;
  for (const auto& slot : slots_) {
    if (!slot.busy && !slot.scope.empty() && !slot.prefixes.empty())
      ++copies[completed_prefix(slot)];
  }

  // Bound second chances so a large scan can keep its own working set.
  // Busy slots already have a lease. Only rank completed unique entries.
  std::vector<std::uint64_t> reused_at;
  for (const auto& s : slots_) {
    if (!s.busy && s.reused && !s.scope.empty() && !s.prefixes.empty() &&
        clock_ - s.used < 2 * slots_.size() && copies.at(completed_prefix(s)) == 1) {
      reused_at.push_back(s.used);
    }
  }
  const auto budget = std::max<std::size_t>(1, slots_.size() / 3);
  std::uint64_t cutoff = 0;
  if (reused_at.size() > budget) {
    auto first = reused_at.end() - budget;
    std::nth_element(reused_at.begin(), first, reused_at.end());
    cutoff = *first;
  }

  const auto rank = [&](const Slot& s) {
    const bool duplicate = !s.busy && !s.scope.empty() && !s.prefixes.empty() &&
                           copies.at(completed_prefix(s)) > 1;
    // Give a recently reused conversation a second chance during a scan.
    const bool recent = !duplicate && s.reused && s.used >= cutoff &&
                        clock_ - s.used < 2 * slots_.size();
    return std::tuple{s.busy, !duplicate, recent, s.used};
  };
  return *std::min_element(slots_.begin(), slots_.end(),
      [&](const Slot& a, const Slot& b) { return rank(a) < rank(b); });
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
