#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/runtime/infer/runtime/infer_runtime_types.h"

namespace naim::infer {

// One pool per local llama-server. A lease holds one physical slot until
// the upstream response completes. Failure leaves no reusable owner.
class UserKvSlots final {
 public:
  static constexpr std::int64_t kHeavyBackgroundPromptTokens = 4096;
  static constexpr std::size_t kHeavyBackgroundPromptBytes = 16 * 1024;

  class Lease final {
   public:
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    ~Lease();
    void Commit(std::int64_t prompt_tokens = 0) {
      complete_ = true;
      prompt_tokens_ = prompt_tokens;
    }

   private:
    friend class UserKvSlots;
    Lease(UserKvSlots& pool, std::size_t index, std::string scope, bool heavy)
        : pool_(pool), index_(index), scope_(std::move(scope)), heavy_(heavy) {}
    UserKvSlots& pool_;
    std::size_t index_;
    std::string scope_;
    bool heavy_ = false;
    bool complete_ = false;
    std::int64_t prompt_tokens_ = 0;
  };

  UserKvSlots(int count, std::string key);
  // A canceled wait returns no lease and does not change any slot metadata.
  std::unique_ptr<Lease> Acquire(
      nlohmann::ordered_json& payload, const std::function<bool()>& canceled = {},
      std::size_t request_bytes = 0,
      std::optional<std::int64_t> counted_prompt_tokens = std::nullopt);
  std::optional<nlohmann::json> Query(const nlohmann::ordered_json& query);
  // Only a verified owner may query its own prefix. No slot handle or
  // checkpoint leaves the worker.
  nlohmann::json Match(const nlohmann::ordered_json& query);

 private:
  struct PrefixCheckpoint {
    std::size_t index;
    std::uint64_t hash;
  };

  struct Slot {
    std::string scope;
    std::vector<PrefixCheckpoint> prefixes;
    std::uint64_t used = 0;
    std::int64_t prompt_tokens = 0;
    std::size_t busy_prefix_limit = 0;
    bool reused = false;
    bool busy = false;
    bool reserved = false;
  };
  struct Selection {
    std::size_t index;
    std::size_t matched = 0;
    std::size_t busy = 0;
    std::size_t available = 0;
  };
  std::string Scope(const nlohmann::ordered_json& payload, bool& interactive) const;
  static std::size_t MatchedPrefix(const Slot& slot, const std::string& scope,
                                   const std::vector<std::uint64_t>& hashes);
  std::size_t SelectEvictionSlot(bool reserved) const;
  Selection Select(const std::string& scope, const std::vector<std::uint64_t>& hashes,
                   bool interactive, bool rank_eviction = false) const;
  bool HasFreeSlot(bool interactive, bool heavy = false) const;
  void UpdateQueuePriority();
  void WakeSlotWaiters();
  bool WaitForQueuedSlot(std::unique_lock<std::mutex>& lock, bool short_request,
                         bool interactive, bool heavy, const std::function<bool()>& canceled);

  struct Waiter {
    bool interactive;
    bool heavy;
  };
  std::list<Waiter> short_waiters_;
  std::list<Waiter> regular_waiters_;
  int short_bypasses_ = 0;
  bool priority_active_ = false;
  bool heavy_background_active_ = false;

  std::mutex mutex_;
  std::condition_variable available_;
  std::vector<Slot> slots_;
  std::uint64_t clock_ = 0;
  const std::string key_;
};

// A llama.cpp plane with enable_prefix_caching=false keeps no prompt of one
// request for the next one. llama-server starts without the prompt cache and
// without the host memory cache, and the gateway sets cache_prompt=false in
// each chat request, so a caller cannot turn the cache on again.
class LlamaPromptCachePolicy final {
 public:
  std::vector<std::string> LaunchArgs(const RuntimeConfig& config) const;
  void ApplyToRequest(const RuntimeConfig& config, nlohmann::ordered_json* payload) const;
};

}  // namespace naim::infer
