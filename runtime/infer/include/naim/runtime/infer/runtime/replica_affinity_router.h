#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "naim/runtime/infer/runtime/replica_cost_profile.h"

namespace naim::infer {

// Rank eligible replicas by remaining prefill, generation and outstanding
// work. Cache affinity is a routing hint. The worker validates the actual KV
// prefix and owner before it uses either cache.
class ReplicaAffinityRouter final {
 public:
  static constexpr int kBusyRequests = 4;
  // A smaller prompt gives no useful speed sample.
  static constexpr std::int64_t kMinSpeedSampleTokens = 256;

  // The timings of one llama-server chat response.
  struct PromptTiming {
    std::int64_t prompt_tokens = 0;
    std::int64_t cached_tokens = 0;
    double prompt_ms = 0;
    double predicted_ms = 0;
    std::int64_t predicted_tokens = 0;
  };

  static constexpr std::size_t kMaxProbePoints = 1024;
  static constexpr std::size_t kMaxShadowProbes = 8;
  struct SlotState {
    std::size_t matched = 0;
    std::size_t busy = 0;
    std::size_t slots = 0;
    std::size_t available = 0;
    bool interactive = false;
    std::size_t reserved = 0;
    std::optional<bool> heavy_background = std::nullopt;
  };
  struct SlotStates : std::unordered_map<std::string, SlotState> {
    using std::unordered_map<std::string, SlotState>::unordered_map;
    std::vector<std::string> shortlist;
    bool adaptive = false;
    std::size_t attempted = 0;
    std::vector<std::string> timed_out_workers;
  };
  enum class ProbeMode { Shadow, Adaptive };
  struct ProbePlan {
    std::vector<std::string> workers;
    std::vector<std::string> shortlist;
    std::vector<std::uint64_t> hashes;
    bool adaptive = false;
    std::string fallback_worker;
  };
  struct ProbeMetrics {
    std::uint64_t batches = 0;
    std::uint64_t eligible = 0;
    std::uint64_t requested = 0;
    std::uint64_t fallback = 0;
    std::uint64_t shadow_compared = 0;
    std::uint64_t shadow_missed = 0;
  };
  static ProbeMode ConfiguredProbeMode();
  ProbePlan PlanProbes(const std::vector<std::string>& routable,
                       const std::string& body, int parallel_slots, ProbeMode mode,
                       bool avoid_recent_failures = false);
  ProbeMetrics ProbeStatistics();
  struct RouteEstimate {
    std::size_t prefix_bytes = 0;
    double service_ms = 0;
    double wait_ms = 0;
    std::optional<double> cost_ms;
    std::optional<double> idle_cost_ms;
    double reserved_compute_ms = 0;
    std::optional<bool> shadow_contains_chosen;
    bool shortlist_fallback = false;
    double prediction_wait_ms = 0;
    bool warm = false;
    bool background = false;
    bool profile_selected = false;
    std::size_t timed_out_workers_skipped = 0;
    std::optional<ModelForecast> forecast;
    // Set on verified idle routes. True means a substantial live prefix.
    std::optional<bool> idle_prefix_hit;
  };

  explicit ReplicaAffinityRouter(std::size_t capacity = 16384);

  // Chooses one of the routable base URLs (not empty) for the request body
  // and counts it as open until Release.
  std::string Acquire(const std::vector<std::string>& routable,
                      const std::string& body, int parallel_slots = 1,
                      std::uint64_t* ticket = nullptr,
                      RouteEstimate* estimate = nullptr,
                      bool require_signed_scope = false, bool allow_cache = true,
                      const SlotStates* live = nullptr, bool observe = false,
                      const ModelWork* model_work = nullptr, bool adaptive_cost = false,
                      std::string_view baseline_upstream = {});
  // A ticket identifies the exact request even when replies arrive out of order.

  void Release(const std::string& upstream, std::uint64_t ticket = 0,
               bool keep_prefix = true);
  // Records the timings of a request of request_bytes that upstream answered.
  void Observe(const std::string& upstream, std::size_t request_bytes,
               const PromptTiming& timing, double elapsed_ms = 0,
               std::uint64_t ticket = 0);
  void ObserveExecution(const std::string& upstream, const ModelWork& work,
                        const RouteEstimate& estimate, const ModelExecution& execution);
  // The timings of a llama-server response, or none when it has no complete
  // timings object.
  static std::optional<PromptTiming> ParseTimings(const std::string& json);

  // Prefix hashes at message ends and within long messages. Empty for
  // a body that is not a chat request.
  std::vector<std::uint64_t> PrefixHashes(const std::string& body) const;

 private:
  // Hash of a message prefix and the request bytes through that message.
  struct PrefixPoint {
    std::uint64_t hash = 0;
    std::size_t bytes = 0;
  };
  // Exponential means of the measured replica times.
  struct Speed {
    double prefill_tokens_per_ms = 0;
    double background_prefill_tokens_per_ms = 0;
    double warm_prefill_tokens_per_ms = 0;
    double warm_prefill_overhead_ms = 0;
    double decode_ms_per_token = 0;
    double decode_ms = 0;
    double background_decode_ms_per_token = 0;
    double background_decode_ms = 0;
    // Speculative decode includes a per-turn cost. A mean token rate
    // overestimates this cost when long and short completions alternate.
    struct DecodeSample {
      double ms = 0;
      double tokens = 0;
    };
    std::array<DecodeSample, 33> interactive_decode{};
    double interactive_request_ms = 0;
    struct FirstTextSample {
      double ms = 0;
      std::size_t count = 0;
    };
    // Indexed by prompt size class, then by substantial live prefix.
    std::unordered_map<std::size_t, std::array<FirstTextSample, 2>> idle_first_text;
    double protected_overlap_ratio = 0;
    double proxy_ms = 0;
    double request_ms = 0;
  };
  using Clock = std::chrono::steady_clock;
  struct Work {
    std::uint64_t ticket = 0;
    Clock::time_point started;
    double service_ms = 0;
    double prefill_ms = 0;
    std::size_t prompt_bytes = 0;
    std::size_t uncached_bytes = 0;
    std::size_t output_bucket = 0;
    std::vector<std::uint64_t> hashes;
    std::size_t slots = 1;
    bool advance_cold_interactive = false;
    bool verified_background = false;
    bool verified_interactive = false;
    bool protected_overlap = false;
    std::vector<std::uint64_t> probe_hashes;
  };
  struct RequestShape {
    std::vector<PrefixPoint> points;
    double max_output = 0;
    bool affinity_allowed = true;
    bool has_scope = false;
  };

  RequestShape Describe(const std::string& body) const;
  using PromptHistory = std::deque<std::vector<std::uint64_t>>;
  struct PrefixMatch {
    std::size_t bytes = 0;
    std::size_t index = 0;
  };
  PrefixMatch MatchPrefix(const std::vector<PrefixPoint>& points,
                          const PromptHistory& history) const;
  double EstimatePrefill(const Speed& speed, double tokens_per_ms,
                         std::size_t total_bytes, std::size_t known_bytes) const;
  static double PrefillRate(const Speed& speed, bool background);
  static double EstimateService(const Speed& speed, double prefill_ms,
                                double output_tokens, bool background);
  static double EstimatePriorityWait(const std::vector<Work>& work,
                                     std::size_t parallel_slots,
                                     Clock::time_point now, double service_ms,
                                     double prefill_ms_per_byte);
  static double EstimateBackgroundHeadroom(const std::vector<Work>& work,
                                           Clock::time_point now, double prefill_ms,
                                           double prefill_ms_per_byte);
  static double EstimateWait(const std::vector<Work>& work, int parallel_slots,
                             Clock::time_point now, double service_ms);


  std::mutex mutex_;
  std::size_t capacity_;
  std::unordered_map<std::string, PromptHistory> history_;
  std::unordered_map<std::string, std::vector<Work>> open_;
  std::unordered_map<std::string, Speed> speeds_;
  double bytes_per_token_ = 0;
  // Observed generated tokens by log2 bucket of the requested limit.
  std::array<double, 33> output_by_limit_{};
  std::array<double, 33> background_output_by_limit_{};
  std::uint64_t next_ticket_ = 0;
  std::uint64_t turn_ = 0;
  std::uint64_t probe_turn_ = 0;
  ProbeMetrics probe_metrics_;
  ReplicaCostProfile cost_profile_;
  std::unordered_map<std::string, PromptHistory> probe_history_;
  struct SlotObservation {
    SlotState state;
    Clock::time_point sampled;
  };
  std::unordered_map<std::string, SlotObservation> observed_slots_;
  std::unordered_map<std::string, Clock::time_point> probe_retry_after_;
  std::uint64_t cold_interactive_turn_ = 0;
  // Recent successful foreground completions across the replica group.
  std::array<Clock::time_point, 3> recent_foreground_{};
  std::size_t next_foreground_ = 0;
};

}  // namespace naim::infer
