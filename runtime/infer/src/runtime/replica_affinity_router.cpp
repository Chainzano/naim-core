#include "naim/runtime/infer/runtime/replica_affinity_router.h"

#include "naim/runtime/infer/runtime/llama_prompt_cache_policy.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <string_view>
#include <tuple>
#include <functional>
#include <iterator>
#include <limits>

#include <nlohmann/json.hpp>

namespace naim::infer {

ReplicaAffinityRouter::ReplicaAffinityRouter(std::size_t capacity)
    : capacity_(std::max<std::size_t>(capacity, 1)) {}

namespace {

// Bytes of serialized request text per prompt token before a measurement
// (Qwen chat requests on gpu01 were 3.5).
constexpr double kDefaultBytesPerToken = 3.5;
// Weight of a new sample in the exponential means.
constexpr double kSampleWeight = 0.3;

double Mean(double current, double sample) {
  return current <= 0 ? sample : current + kSampleWeight * (sample - current);
}

bool LooksLikeSignedField(const nlohmann::ordered_json& request, const char* key) {
  const auto found = request.find(key);
  if (found == request.end() || !found->is_string()) return false;
  const auto& text = found->get_ref<const std::string&>();
  return text.size() == 64 &&
         text.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::size_t OutputBucket(double max_output) {
  return std::bit_width(static_cast<std::uint32_t>(std::clamp(
      max_output, 0.0, static_cast<double>(std::numeric_limits<std::uint32_t>::max()))));
}

}  // namespace

ReplicaAffinityRouter::RequestShape
ReplicaAffinityRouter::Describe(const std::string& body) const {
  const auto request = nlohmann::ordered_json::parse(body, nullptr, false);
  if (!request.is_object() || !request.contains("messages") ||
      !request.at("messages").is_array()) {
    return {};
  }
  // The chat template puts the tools before the messages.
  const std::hash<std::string> hash;
  // These are routing hints only. The server verifies the token prefix.
  // Preserve schema order and distinguish templates that render different tokens.
  std::uint64_t chain = 0;
  for (const auto* key : {"__naim_kv_scope", "__naim_kv_proof", "model", "chat_template", "chat_template_kwargs", "tools"}) {
    if (request.contains(key)) {
      chain = hash(std::to_string(chain) + key + request.at(key).dump());
    }
  }
  std::size_t bytes = request.contains("tools") ? request.at("tools").dump().size() : 0;
  RequestShape shape;
  shape.has_scope = request.contains("__naim_kv_scope") || request.contains("__naim_kv_proof");
  shape.affinity_allowed = (!request.contains("cache_prompt") || request.at("cache_prompt") == true) &&
      (!shape.has_scope || (LooksLikeSignedField(request, "__naim_kv_scope") &&
                            LooksLikeSignedField(request, "__naim_kv_proof")));
  for (const auto* key : {"max_completion_tokens", "max_tokens"}) {
    const auto value = request.find(key);
    if (value != request.end() && value->is_number() && value->get<double>() > 0) {
      shape.max_output = value->get<double>();
      break;
    }
  }
  auto& points = shape.points;
  points.reserve(request.at("messages").size());
  for (const auto& message : request.at("messages")) {
    const auto text = message.dump();
    // Long system messages often end with changing session data. Keep
    // intermediate points without retaining prompt text or hashing it twice.
    constexpr std::size_t block = 512;
    std::size_t offset = 0;
    while (text.size() - offset > block) {
      chain = hash(std::to_string(chain) + text.substr(offset, block));
      offset += block;
      points.push_back(PrefixPoint{chain, bytes + offset});
    }
    chain = hash(std::to_string(chain) + text.substr(offset));
    bytes += text.size();
    points.push_back(PrefixPoint{chain, bytes});
  }
  return shape;
}

std::vector<std::uint64_t> ReplicaAffinityRouter::PrefixHashes(
    const std::string& body) const {
  std::vector<std::uint64_t> hashes;
  for (const auto& point : Describe(body).points) {
    hashes.push_back(point.hash);
  }
  return hashes;
}

std::optional<ReplicaAffinityRouter::PromptTiming>
ReplicaAffinityRouter::ParseTimings(const std::string& json) {
  const auto timings = nlohmann::json::parse(json, nullptr, false);
  if (!timings.is_object()) {
    return std::nullopt;
  }
  const auto number = [&](const char* key) -> std::optional<double> {
    const auto found = timings.find(key);
    if (found == timings.end() || !found->is_number() ||
        !std::isfinite(found->get<double>())) {
      return std::nullopt;
    }
    return found->get<double>();
  };
  const auto prompt_n = number("prompt_n");
  const auto prompt_ms = number("prompt_ms");
  if (!prompt_n || !prompt_ms || *prompt_n < 0 || *prompt_ms < 0) {
    return std::nullopt;
  }
  PromptTiming timing;
  // llama-server uses int counters for token counts.
  constexpr double max_tokens = std::numeric_limits<int>::max();
  timing.prompt_tokens =
      static_cast<std::int64_t>(std::min(*prompt_n, max_tokens));
  timing.prompt_ms = *prompt_ms;
  timing.cached_tokens =
      static_cast<std::int64_t>(std::clamp(number("cache_n").value_or(0), 0.0, max_tokens));
  timing.predicted_tokens = static_cast<std::int64_t>(
      std::clamp(number("predicted_n").value_or(0), 0.0, max_tokens));
  timing.predicted_ms = std::max(0.0, number("predicted_ms").value_or(0));
  return timing;
}

void ReplicaAffinityRouter::Observe(const std::string& upstream,
                                    std::size_t request_bytes,
                                    const PromptTiming& timing,
                                    double elapsed_ms,
                                    std::uint64_t ticket) {
  const std::lock_guard lock(mutex_);
  auto& speed = speeds_[upstream];
  const double engine_ms = timing.prompt_ms + timing.predicted_ms;
  speed.request_ms = Mean(speed.request_ms, engine_ms);
  const double overhead_ms = elapsed_ms - engine_ms;
  if (overhead_ms > 0) {
    // Measured proxy overhead can also contain queue wait. A low observation
    // removes that inflation immediately, while upward changes are gradual.
    speed.proxy_ms = std::min(overhead_ms, Mean(speed.proxy_ms, overhead_ms));
  }
  std::size_t output_bucket = 0;
  bool background = false;
  bool interactive = false;
  if (ticket != 0) {
    if (const auto found = open_.find(upstream); found != open_.end()) {
      const auto work = std::find_if(found->second.begin(), found->second.end(),
                                     [&](const auto& pending) {
                                       return pending.ticket == ticket;
                                     });
      // Match the same serialized prompt bytes used by EstimateService.
      if (work != found->second.end() && work->prompt_bytes > 0) {
        request_bytes = work->prompt_bytes;
        output_bucket = work->output_bucket;
        background = work->verified_background;
        interactive = work->verified_interactive;
        if (work->protected_overlap && timing.predicted_tokens > 1 &&
            engine_ms > 0 && work->service_ms > 0) {
          // Learn how much of a turn the responsive scheduler actually
          // loses to a competing prefill. Keep a lane share as a floor.
          const double floor = 1.0 / static_cast<double>(work->slots);
          speed.protected_overlap_ratio = Mean(speed.protected_overlap_ratio,
              std::clamp(engine_ms / work->service_ms - 1.0, floor, 1.0));
        }
      }
    }
  }
  if (interactive && timing.predicted_tokens > 1 && engine_ms > 0) {
    speed.interactive_request_ms = Mean(speed.interactive_request_ms, engine_ms);
    recent_foreground_[next_foreground_] = Clock::now();
    next_foreground_ = (next_foreground_ + 1) % recent_foreground_.size();
  }
  const auto tokens = timing.prompt_tokens + timing.cached_tokens;
  if (tokens > 0 && request_bytes > 0) {
    bytes_per_token_ = Mean(bytes_per_token_, request_bytes / static_cast<double>(tokens));
  }
  if (timing.prompt_tokens >= kMinSpeedSampleTokens && timing.prompt_ms > 0) {
    auto& prefill_rate = background ? speed.background_prefill_tokens_per_ms
                                    : speed.prefill_tokens_per_ms;
    prefill_rate = Mean(prefill_rate, timing.prompt_tokens / timing.prompt_ms);
  } else if (interactive && timing.cached_tokens > 0 && timing.prompt_tokens > 1 &&
             timing.prompt_ms > 0 && timing.predicted_tokens > 1) {
    // Bootstrap a conservative rate from useful warm traffic. Fixed work in
    // this sample only lowers the estimate. Keep long-prefill calibration separate.
    speed.warm_prefill_tokens_per_ms = Mean(
        speed.warm_prefill_tokens_per_ms, timing.prompt_tokens / timing.prompt_ms);
  }
  if (!background && timing.cached_tokens > 0 && timing.prompt_tokens < kMinSpeedSampleTokens &&
      timing.prompt_ms > 0 &&
      speed.prefill_tokens_per_ms > 0) {
    const auto overhead = std::max(
        0.0, timing.prompt_ms - timing.prompt_tokens / speed.prefill_tokens_per_ms);
    speed.warm_prefill_overhead_ms = Mean(speed.warm_prefill_overhead_ms, overhead);
  }
  // One sampled token has no decode interval. Its near-zero duration
  // cannot predict generation or output length for the next turn.
  if (timing.predicted_ms > 0 && timing.predicted_tokens != 1) {
    auto& decode = background ? speed.background_decode_ms : speed.decode_ms;
    auto& decode_rate = background ? speed.background_decode_ms_per_token
                                   : speed.decode_ms_per_token;
    decode = Mean(decode, timing.predicted_ms);
    if (timing.predicted_tokens > 0) {
      decode_rate = Mean(decode_rate, timing.predicted_ms / timing.predicted_tokens);
      if (interactive) {
        auto& sample = speed.interactive_decode[output_bucket];
        sample.ms = Mean(sample.ms, timing.predicted_ms);
        sample.tokens = Mean(sample.tokens, timing.predicted_tokens);
      }
      auto& lengths = background ? background_output_by_limit_ : output_by_limit_;
      auto& expected = lengths[output_bucket];
      expected = Mean(expected, timing.predicted_tokens);
    }
  }
}

ReplicaAffinityRouter::PrefixMatch ReplicaAffinityRouter::MatchPrefix(
    const std::vector<PrefixPoint>& points, const PromptHistory& history) const {
  PrefixMatch best;
  const auto point_count = std::min(points.size(), capacity_);
  for (std::size_t i = 0; i < history.size(); ++i) {
    const auto& hashes = history[i];
    const auto limit = std::min(point_count, hashes.size());
    std::size_t matched = 0;
    while (matched < limit && points[matched].hash == hashes[matched]) ++matched;
    // A small common header cannot predict use of a resident slot.
    if (matched > 0 && matched >= limit / 2 + limit % 2 &&
        points[matched - 1].bytes >= best.bytes) {
      best = {points[matched - 1].bytes, i};
    }
  }
  return best;
}

double ReplicaAffinityRouter::PrefillRate(const Speed& speed, bool background) {
  if (background && speed.background_prefill_tokens_per_ms > 0)
    return speed.background_prefill_tokens_per_ms;
  if (speed.prefill_tokens_per_ms > 0) return speed.prefill_tokens_per_ms;
  if (!background && speed.warm_prefill_tokens_per_ms > 0)
    return speed.warm_prefill_tokens_per_ms;
  return speed.background_prefill_tokens_per_ms;
}

double ReplicaAffinityRouter::EstimatePrefill(
    const Speed& speed, double tokens_per_ms, std::size_t total_bytes,
    std::size_t known_bytes) const {
  const auto bytes_per_token = bytes_per_token_ > 0 ? bytes_per_token_ : kDefaultBytesPerToken;
  return (total_bytes - known_bytes) / bytes_per_token / tokens_per_ms +
         (known_bytes > 0 ? speed.warm_prefill_overhead_ms : 0);
}

double ReplicaAffinityRouter::EstimateService(
    const Speed& speed, double prefill_ms, double output_tokens, bool background) {
  const auto decode_rate = background ? speed.background_decode_ms_per_token
                                      : speed.decode_ms_per_token;
  const auto decode_ms = output_tokens > 0 && decode_rate > 0
                             ? output_tokens * decode_rate
                             : background ? speed.background_decode_ms : speed.decode_ms;
  return prefill_ms + decode_ms + speed.proxy_ms;
}

double ReplicaAffinityRouter::EstimatePriorityWait(
    const std::vector<Work>& work, std::size_t parallel_slots,
    Clock::time_point now, double service_ms, double prefill_ms_per_byte) {
  const auto lane_share = service_ms / static_cast<double>(parallel_slots);
  double wait = 0;
  for (const auto& request : work) {
    const auto age = std::chrono::duration<double, std::milli>(now - request.started).count();
    // A reserved sequence does not reserve prefill compute. If a background
    // input can fill batches for longer than this turn, allow an extra turn
    // of overlap cost. The worker can yield before its full prefill ends.
    const auto prefill = request.prefill_ms > 0 ? request.prefill_ms
                                                 : request.uncached_bytes * prefill_ms_per_byte;
    const auto overlap = std::clamp(prefill - age - service_ms, 0.0, service_ms);
    wait += std::max(lane_share, overlap);
  }
  return wait;
}

double ReplicaAffinityRouter::EstimateBackgroundHeadroom(
    const std::vector<Work>& work, Clock::time_point now, double prefill_ms,
    double prefill_ms_per_byte) {
  double unavailable = 0;
  for (const auto& request : work) {
    if (!request.verified_background) continue;
    const auto age = std::chrono::duration<double, std::milli>(now - request.started).count();
    // Two bulk prefills also reduce compute available for the next interactive
    // request. Price only their estimated shared prefill interval.
    const auto remaining = request.prefill_ms > 0 ? request.prefill_ms
                                                  : request.uncached_bytes * prefill_ms_per_byte;
    unavailable += std::clamp(remaining - age, 0.0, prefill_ms);
  }
  return unavailable;
}

double ReplicaAffinityRouter::EstimateWait(
    const std::vector<Work>& work, int parallel_slots,
    Clock::time_point now, double service_ms) {
  const auto slots = static_cast<std::size_t>(std::max(1, parallel_slots));
  std::vector<double> lanes(std::min(slots, work.size() + 1), 0);
  for (const auto& request : work) {
    const auto age = std::chrono::duration<double, std::milli>(now - request.started).count();
    // An overdue request is still in flight. Estimate a residual from its
    // original service cost instead of treating its sequence slot as free.
    const auto remaining = std::max(request.service_ms - age, request.service_ms / 2);
    *std::min_element(lanes.begin(), lanes.end()) += remaining;
  }
  const auto queue = *std::min_element(lanes.begin(), lanes.end());
  // Work still decoding in other slots shares engine time with this request.
  double contention = 0;
  for (const auto lane : lanes)
    contention += std::min(service_ms, lane - queue);
  // An overlap uses engine time in both directions. Count the additional
  // delay to requests already running as part of the routing cost.
  return queue + 2 * contention;
}

ReplicaAffinityRouter::ProbeMode ReplicaAffinityRouter::ConfiguredProbeMode() {
  const auto* value = std::getenv("NAIM_INFER_REPLICA_PROBE_MODE");
  return value && std::string_view(value) == "adaptive" ? ProbeMode::Adaptive : ProbeMode::Shadow;
}

ReplicaAffinityRouter::ProbeMetrics ReplicaAffinityRouter::ProbeStatistics() {
  const std::lock_guard lock(mutex_);
  return probe_metrics_;
}

ReplicaAffinityRouter::ProbePlan ReplicaAffinityRouter::PlanProbes(
    const std::vector<std::string>& routable, const std::string& body,
    int parallel_slots, ProbeMode mode, bool avoid_recent_failures) {
  ProbePlan plan{routable, {}, {}, false, {}};
  if (routable.empty()) return plan;
  const auto shape = Describe(body);
  if (shape.points.size() <= kMaxProbePoints) {
    plan.hashes.reserve(shape.points.size());
    for (const auto& point : shape.points) plan.hashes.push_back(point.hash);
  }
  const std::lock_guard lock(mutex_);
  ++probe_metrics_.batches;
  probe_metrics_.eligible += routable.size();
  const auto now = Clock::now();
  if (avoid_recent_failures) {
    std::erase_if(plan.workers, [&](const auto& worker) {
      const auto retry = probe_retry_after_.find(worker);
      return retry != probe_retry_after_.end() && now < retry->second;
    });
  }
  if (plan.workers.size() <= 2 || !shape.has_scope || !shape.affinity_allowed) {
    if (mode == ProbeMode::Adaptive && (!shape.has_scope || !shape.affinity_allowed))
      plan.workers.clear();
    probe_metrics_.requested += plan.workers.size();
    return plan;
  }

  const auto probe_candidates = plan.workers;
  const auto slots = static_cast<std::size_t>(std::max(1, parallel_slots));
  const auto total_bytes = shape.points.empty() ? 0 : shape.points.back().bytes;
  const auto bucket = OutputBucket(shape.max_output);
  const auto estimated_output = [&](const auto& samples) {
    for (auto index = bucket; index > 0; --index)
      if (samples[index] > 0) return samples[index];
    return samples[0];
  };
  const auto output_tokens = std::max(estimated_output(output_by_limit_),
                                       estimated_output(background_output_by_limit_));
  std::vector<double> known_rates;
  for (const auto& worker : probe_candidates) {
    if (const auto speed = speeds_.find(worker); speed != speeds_.end()) {
      if (const auto rate = PrefillRate(speed->second, false); rate > 0)
        known_rates.push_back(rate);
    }
  }
  std::sort(known_rates.begin(), known_rates.end());
  const double prior_rate = known_rates.empty() ? 1.0 : known_rates[known_rates.size() / 2];
  const auto start = probe_turn_++ % probe_candidates.size();
  struct Candidate {
    std::string worker;
    std::size_t pending = 0;
    std::size_t matched = 0;
    double cost = 0;
    bool saturated = false;
    Clock::time_point sampled;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(probe_candidates.size());
  const Speed unmeasured_speed;
  for (std::size_t i = 0; i < probe_candidates.size(); ++i) {
    const auto& worker = probe_candidates[(start + i) % probe_candidates.size()];
    const auto leases = open_.find(worker);
    const auto pending = leases == open_.end() ? 0 : leases->second.size();
    const auto previous = observed_slots_.find(worker);
    const bool fresh = previous != observed_slots_.end() &&
                       now - previous->second.sampled < std::chrono::seconds(2);
    const auto busy = fresh ? std::max(pending, previous->second.state.busy) : pending;
    const auto history = probe_history_.find(worker);
    const auto prefix = history == probe_history_.end()
                            ? PrefixMatch{} : MatchPrefix(shape.points, history->second);
    // Historical cache entries only help select a probe. Discount possible
    // reuse because another gateway can change a slot before this request.
    const auto candidate_bytes = prefix.bytes - prefix.bytes / 4;
    const auto observed_speed = speeds_.find(worker);
    const auto& speed = observed_speed == speeds_.end() ? unmeasured_speed : observed_speed->second;
    const double own_rate = PrefillRate(speed, false);
    const double prefill = EstimatePrefill(speed, own_rate > 0 ? own_rate : prior_rate,
                                           total_bytes, candidate_bytes);
    const double service = std::max(1.0, EstimateService(speed, prefill, output_tokens, false));
    const auto capacity = fresh ? previous->second.state.slots : slots;
    const double wait = leases == open_.end()
                            ? 0 : EstimateWait(leases->second, parallel_slots, now, service);
    const double shared_compute = service * static_cast<double>(busy) /
                                  static_cast<double>(std::max<std::size_t>(1, capacity));
    const bool saturated = busy >= capacity;
    candidates.push_back({worker, busy, prefix.bytes, service + wait + shared_compute, saturated,
                          previous == observed_slots_.end() ? Clock::time_point{} : previous->second.sampled});
  }
  std::stable_sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
    return std::tie(a.saturated, a.cost, a.pending) < std::tie(b.saturated, b.cost, b.pending);
  });
  const auto& fastest = candidates.front();
  auto second = std::next(candidates.begin());
  if (fastest.matched == 0) {
    // One probe follows the measured cost. The other gives ready cold
    // peers a chance to get fresh state or their first speed sample.
    second = std::min_element(second, candidates.end(), [](const auto& a, const auto& b) {
      return std::tie(a.saturated, a.pending, a.sampled, a.cost) <
             std::tie(b.saturated, b.pending, b.sampled, b.cost);
    });
  }
  plan.shortlist = {fastest.worker, second->worker};
  if (mode == ProbeMode::Adaptive) {
    plan.workers = plan.shortlist;
    plan.adaptive = true;
    const auto spare = std::find_if(candidates.begin(), candidates.end(), [&](const auto& candidate) {
      return candidate.worker != fastest.worker && candidate.worker != second->worker;
    });
    if (spare != candidates.end()) plan.fallback_worker = spare->worker;
  } else if (plan.workers.size() > kMaxShadowProbes) {
    plan.workers = plan.shortlist;
    for (const auto& candidate : candidates) {
      if (plan.workers.size() == kMaxShadowProbes) break;
      if (candidate.worker != fastest.worker && candidate.worker != second->worker)
        plan.workers.push_back(candidate.worker);
    }
  }
  probe_metrics_.requested += plan.workers.size();
  return plan;
}

std::string ReplicaAffinityRouter::Acquire(
    const std::vector<std::string>& eligible, const std::string& body,
    int parallel_slots, std::uint64_t* ticket, RouteEstimate* estimate,
    bool require_signed_scope, bool allow_cache, const SlotStates* live, bool observe,
    const ModelWork* model_work, bool adaptive_cost, std::string_view baseline_upstream) {
  if (ticket != nullptr) *ticket = 0;
  if (estimate != nullptr) *estimate = {};
  if (eligible.empty()) return {};
  const auto shape = Describe(body);
  const auto& points = shape.points;
  const bool allow_affinity = allow_cache && shape.affinity_allowed &&
      (!require_signed_scope || shape.has_scope);
  const auto total_bytes = points.empty() ? 0 : points.back().bytes;
  const std::lock_guard lock(mutex_);
  const auto now = Clock::now();
  bool shortlist_usable = false;
  if (live) {
    if (!observe) {
      for (const auto& url : eligible) {
        const auto probe = live->find(url);
        if (probe != live->end()) {
          observed_slots_.insert_or_assign(url, SlotObservation{probe->second, now});
          probe_retry_after_.erase(url);
        }
      }
      for (const auto& worker : live->timed_out_workers)
        probe_retry_after_.insert_or_assign(worker, now + std::chrono::seconds(2));
    }
    if (live->adaptive && require_signed_scope && shape.has_scope && live->shortlist.size() == 2 &&
        live->shortlist.front() != live->shortlist.back()) {
      std::optional<bool> interactive;
      bool available = false;
      const bool complete = std::all_of(live->shortlist.begin(), live->shortlist.end(), [&](const auto& url) {
        const auto probe = live->find(url);
        if (probe == live->end() || std::find(eligible.begin(), eligible.end(), url) == eligible.end())
          return false;
        const auto& state = probe->second;
        if (interactive && *interactive != state.interactive) return false;
        interactive = state.interactive;
        const auto leases = open_.find(url);
        const auto pending = leases == open_.end() ? 0 : leases->second.size();
        available |= state.available > pending - std::min(pending, state.busy);
        return true;
      });
      shortlist_usable = complete && available;
    }
  }
  const bool shortlist_fallback = live && live->adaptive && !shortlist_usable;
  if (!observe && shortlist_fallback) ++probe_metrics_.fallback;
  const auto& considered = shortlist_usable ? live->shortlist : eligible;
  std::vector<std::string> responsive;
  if (adaptive_cost && considered.size() > 1) {
    for (const auto& worker : considered) {
      const auto retry = probe_retry_after_.find(worker);
      if (retry == probe_retry_after_.end() || now >= retry->second)
        responsive.push_back(worker);
    }
  }
  // A slow KV route is a temporary signal. Keep a last healthy model
  // endpoint eligible even if its KV route timed out.
  const auto& routable = responsive.empty() ? considered : responsive;
  const auto bucket = OutputBucket(shape.max_output);
  // A missing or disagreeing probe cannot establish a trusted class.
  const auto verified_class = [&](bool interactive) {
    return require_signed_scope && shape.has_scope && live &&
        std::all_of(routable.begin(), routable.end(), [&](const auto& url) {
          const auto probe = live->find(url);
          return probe != live->end() && probe->second.interactive == interactive;
        });
  };
  const bool verified_interactive = verified_class(true);
  const bool verified_background = verified_class(false);
  const auto& lengths = verified_background ? background_output_by_limit_ : output_by_limit_;
  double expected = lengths[bucket];
  for (auto index = bucket; expected <= 0 && index > 1;)
    expected = lengths[--index];
  if (expected <= 0) expected = lengths[0];
  const auto output_tokens = shape.max_output > 0 && expected > 0
                                 ? std::min(shape.max_output, expected) : expected;
  // Bulk timing cannot calibrate a foreground turn. A worker may have
  // completed a long background request while its peer was still booting.
  // Keep the cold contention policy until we have a foreground sample.
  // A short foreground prefill does not measure long-input throughput
  // or background decode. Once a real bulk sample exists, use that prior
  // for unsampled peers instead of assuming they decode for free.
  const bool bulk_prior = verified_background &&
      std::any_of(routable.begin(), routable.end(), [&](const auto& upstream) {
        const auto speed = speeds_.find(upstream);
        return speed != speeds_.end() && speed->second.background_prefill_tokens_per_ms > 0;
      });
  const auto request_rate = [&](const Speed& speed) {
    if (bulk_prior) return speed.background_prefill_tokens_per_ms;
    if (verified_interactive && speed.prefill_tokens_per_ms <= 0)
      return speed.warm_prefill_tokens_per_ms;
    return PrefillRate(speed, verified_background);
  };
  const Speed* prior = nullptr;
  double prior_rate = 0;
  for (const auto& upstream : routable) {
    const auto observed = speeds_.find(upstream);
    if (observed != speeds_.end()) {
      const auto rate = request_rate(observed->second);
      if (rate > prior_rate) {
        prior = &observed->second;
        prior_rate = rate;
      }
    }
  }
  const bool measured = total_bytes > 0 && prior != nullptr;
  const auto has_free_slot = [&](const std::string& upstream, const SlotState& state) {
    const auto leases = open_.find(upstream);
    const auto pending = leases == open_.end() ? 0 : leases->second.size();
    // An earlier probe may precede newer grants from this router.
    const auto unseen = pending - std::min(pending, state.busy);
    return state.available > unseen;
  };
  const bool idle_alternative =
      require_signed_scope && (!shape.has_scope || verified_interactive) &&
      std::any_of(routable.begin(), routable.end(), [&](const auto& upstream) {
        const auto leases = open_.find(upstream);
        if (leases != open_.end() && !leases->second.empty()) return false;
        if (!live) return true;
        const auto state = live->find(upstream);
        if (state == live->end()) return !shape.has_scope;
        return state->second.busy == 0 && state->second.available > 0;
      });
  // Reserve compute, not just a sequence slot. A healthy alternative
  // can take its first bulk sample even if all recent turns used one worker.
  std::string protected_worker;
  double protected_turn_ms = std::numeric_limits<double>::infinity();
  bool protected_active = false;
  const auto oldest = recent_foreground_[next_foreground_];
  const auto burst_interval = oldest == Clock::time_point{}
      ? std::numeric_limits<double>::infinity()
      : std::chrono::duration<double, std::milli>(now - oldest).count() /
            static_cast<double>(recent_foreground_.size());
  std::vector<std::string> shareable_bulk;
  std::size_t idle_workers = 0;
  if (verified_background && measured) {
    for (const auto& upstream : routable) {
      const auto& state = live->at(upstream);
      if (!has_free_slot(upstream, state)) continue;
      const auto leases = open_.find(upstream);
      const bool pending = leases != open_.end() && !leases->second.empty();
      const bool active = pending && state.busy <= leases->second.size() &&
          std::all_of(leases->second.begin(), leases->second.end(),
                      [](const Work& w) { return w.verified_interactive; });
      // A spare background lane is usable only when the live probe
      // agrees with our lease. Never stack onto an unknown or queued job.
      if (pending && leases->second.size() == 1 && state.busy == 1 &&
          state.reserved > 0 && state.slots > state.reserved + 1 &&
          leases->second.front().verified_background)
        shareable_bulk.push_back(upstream);
      if (!active && (state.busy || pending)) continue;
      if (!active) ++idle_workers;
      const auto speed = speeds_.find(upstream);
      if (speed == speeds_.end()) continue;
      const auto turn_ms = speed->second.interactive_request_ms;
      if (turn_ms > 0 && turn_ms < protected_turn_ms) {
        protected_turn_ms = turn_ms;
        protected_worker = upstream;
        protected_active = active;
      }
    }
  }
  const bool last_lane = idle_workers < (protected_active ? 1u : 2u);
  if (last_lane && shareable_bulk.empty()) protected_worker.clear();
  const auto slots = static_cast<std::size_t>(std::max(1, parallel_slots));

  std::string chosen;
  double best_cost = std::numeric_limits<double>::infinity();
  std::optional<double> idle_cost;
  bool best_blocking_prefill = true;
  std::optional<bool> selected_heavy_background;
  double selected_service = 0;
  double selected_prefill = 0;
  double selected_wait = 0;
  bool selected_overlap = false;
  std::optional<ModelForecast> selected_forecast;
  double selected_prediction_wait_ms = 0;
  bool selected_idle = false;
  std::optional<bool> selected_idle_prefix_hit;
  struct Alternative {
    std::string worker;
    PrefixMatch match;
    std::optional<ModelForecast> forecast;
    std::optional<bool> idle_prefix_hit;
    double service;
    double prefill;
    double wait;
    double prediction_wait;
    double cost;
  };
  std::optional<Alternative> alternative;
  double alternative_score = std::numeric_limits<double>::infinity();
  std::optional<Alternative> idle_prefix;
  double considered_reservation_ms = 0;
  bool best_calibrated = false;
  PrefixMatch selected_prefix;
  std::size_t least_open = std::numeric_limits<std::size_t>::max();
  std::size_t best_prefix = 0;
  // A probe miss is cold. Never revive history after a worker restart,
  // failed lease or replacement by a request outside this gateway.
  const bool free_worker = live && std::any_of(routable.begin(), routable.end(),
      [&](const auto& url) {
        const auto it = live->find(url);
        return it != live->end() && has_free_slot(url, it->second);
      });
  // A probe reports matching serialized messages, not the number of
  // tokens that the engine can actually reuse. For a busy worker without
  // foreground timings, do not credit more reuse than a measured idle
  // warm alternative. Keep the actual hint for the lease and telemetry.
  std::size_t idle_warm_bytes = 0;
  if (verified_interactive && allow_affinity && measured) {
    for (const auto& peer : routable) {
      const auto& state = live->at(peer);
      if (state.busy || !state.available || !state.matched || state.matched > points.size())
        continue;
      const auto leases = open_.find(peer);
      if (leases != open_.end() && !leases->second.empty()) continue;
      const auto speed = speeds_.find(peer);
      if (speed != speeds_.end() && speed->second.interactive_request_ms > 0 &&
          request_rate(speed->second) > 0)
        idle_warm_bytes = std::max(idle_warm_bytes, points[state.matched - 1].bytes);
    }
  }
  const auto bytes_per_token = bytes_per_token_ > 0 ? bytes_per_token_ : kDefaultBytesPerToken;
  const auto substantial_prefix = [=](std::size_t bytes) {
    return bytes >= total_bytes - total_bytes / 4 &&
           bytes / bytes_per_token >= kMinSpeedSampleTokens;
  };
  const bool interactive_cold_order = verified_interactive && !measured;
  const auto start = interactive_cold_order ? cold_interactive_turn_ : turn_;
  if (!observe && !interactive_cold_order) ++turn_;
  const bool rank_by_profile = adaptive_cost && model_work &&
      (!live || !allow_affinity || std::all_of(routable.begin(), routable.end(),
          [&](const auto& worker) { return live->contains(worker); }));
  constexpr auto kRankingSamples = ReplicaCostProfile::kRankingSamples;
  const auto uses_first = [&](const ModelForecast& forecast) {
    return !verified_background && forecast.first_ms.has_value();
  };
  const auto calibrated_forecast = [&](const ModelForecast& forecast) {
    return forecast.samples >= kRankingSamples &&
           (!uses_first(forecast) || forecast.first_samples >= kRankingSamples);
  };
  const auto tail = [&](const ModelForecast& forecast) {
    return uses_first(forecast) ? *forecast.first_tail_ms : forecast.finish_tail_ms;
  };
  std::size_t best_ties = 0;
  for (std::size_t index = 0; index < routable.size(); ++index) {
    const auto& upstream = routable[(start + index) % routable.size()];
    const auto found = open_.find(upstream);
    const auto pending = found == open_.end() ? 0 : found->second.size();
    auto active = pending;
    std::size_t priority_slots = 0;
    bool idle = false;
    bool blocking_prefill = false;
    std::optional<bool> heavy_background;
    PrefixMatch match;
    if (live) {
      const auto probe = live->find(upstream);
      if (probe != live->end()) {
        const auto& state = probe->second;
        const bool available = has_free_slot(upstream, state);
        if (free_worker && !available) continue;
        active = std::max(pending, state.busy);
        idle = active == 0 && available;
        // A protected interactive slot can preempt background batches.
        // Never discount an unclassified lease or a full worker.
        if (verified_interactive && state.reserved > 0 && available &&
            pending > 0 && state.busy <= pending && pending < state.slots &&
            std::all_of(found->second.begin(), found->second.end(),
                        [](const Work& w) { return w.verified_background; })) {
          priority_slots = state.slots;
        }
        if (allow_affinity && available && state.matched > 0 &&
            state.matched <= points.size() && active < state.slots)
          match.bytes = points[state.matched - 1].bytes;
        if (verified_interactive) {
          heavy_background = state.heavy_background;
          if (pending && std::any_of(found->second.begin(), found->second.end(), [](const Work& w) {
                return w.verified_background &&
                       w.uncached_bytes >= UserKvSlots::kHeavyBackgroundPromptBytes;
              })) {
            heavy_background = true;
          }
        }
        if (interactive_cold_order && pending) {
          blocking_prefill = std::any_of(found->second.begin(), found->second.end(),
              [&](const Work& w) {
                return w.verified_background && w.uncached_bytes > total_bytes - match.bytes;
              });
          if (priority_slots > 0 && !blocking_prefill) active = 0;
        }
        if (heavy_background == true && match.bytes <= total_bytes / 2)
          blocking_prefill = true;
      } else if (free_worker) {
        continue;
      }
    } else if (allow_affinity && active < slots) {
      const auto history = history_.find(upstream);
      if (history != history_.end()) match = MatchPrefix(points, history->second);
    }
    const auto known = match.bytes;
    const auto speed = speeds_.find(upstream);
    const auto own_rate = speed != speeds_.end()
                              ? request_rate(speed->second)
                              : 0.0;
    const auto* calibrated_speed = own_rate > 0 ? &speed->second : prior;
    const auto rate = own_rate > 0 ? own_rate : prior_rate;
    const auto credited = active && own_rate <= 0 && idle_warm_bytes > 0
        ? std::min(known, idle_warm_bytes) : known;
    const double prefill = calibrated_speed
        ? EstimatePrefill(*calibrated_speed, rate, total_bytes, credited) : 0.0;
    double service = calibrated_speed
        ? EstimateService(*calibrated_speed, prefill, output_tokens, verified_background)
        : speed != speeds_.end() ? speed->second.request_ms : 0.0;
    // Use this worker's measured duration for the same output-limit class.
    // Avoid multiplying a fast worker's short-answer rate by another
    // worker's long-answer length. Respect a smaller hard output limit.
    if (verified_interactive && own_rate > 0) {
      const auto& sample = speed->second.interactive_decode[bucket];
      if (sample.tokens > 0) {
        const double scale = shape.max_output > 0
            ? std::min(1.0, shape.max_output / sample.tokens) : 1.0;
        service = prefill + sample.ms * scale + speed->second.proxy_ms;
      }
    }
    double wait = 0;
    double reservation_ms = 0;
    bool overlap = false;
    bool calibrated = false;
    double legacy_cost = 0;
    if (measured) {
      // Background work yields at the next batch. Charge contention for
      // occupied lanes instead of waiting for a full decode. A worker with
      // no prefill measurements cannot beat the fastest measured rate on
      // borrowed data alone when an interactive lane is available.
      calibrated = own_rate > 0;
      const auto prefill_ms_per_byte = 1.0 / bytes_per_token / rate;
      wait = priority_slots > 0
          ? EstimatePriorityWait(found->second, priority_slots, now, service,
                                 prefill_ms_per_byte)
          : (pending ? EstimateWait(found->second, parallel_slots, now, service) : 0) +
                (active - pending) * service;
      if (priority_slots > 1 && pending == 1 && calibrated && service > 0 &&
          wait > service / static_cast<double>(priority_slots)) {
        overlap = true;
        const double ratio = calibrated_speed->protected_overlap_ratio;
        if (ratio > 0)
          wait = std::min(wait, service * std::max(ratio, 1.0 / priority_slots));
      }
      if (idle_alternative && pending && known <= total_bytes / 2 &&
          total_bytes / bytes_per_token >= kMinSpeedSampleTokens) {
        // The general queue estimate accounts for work in flight. Two long
        // prefills also compete for batches. Include their shared interval
        // when there is no substantial resident prefix.
        double prefill_overlap = 0;
        for (const auto& work : found->second) {
          const auto age =
              std::chrono::duration<double, std::milli>(now - work.started).count();
          const auto work_prefill = work.prefill_ms > 0 ? work.prefill_ms
                                                       : work.uncached_bytes * prefill_ms_per_byte;
          prefill_overlap = std::max(prefill_overlap, work_prefill - age);
        }
        wait += std::min(prefill, prefill_overlap);
      }
      if (verified_background && pending) {
        wait += EstimateBackgroundHeadroom(found->second, now, prefill, prefill_ms_per_byte);
        // If both jobs can run immediately, charge the new
        // job up to one competing service interval. During a foreground
        // burst, compare this completion delay with the cost of taking the
        // last lane. Do not count the same overlap again as a queued job.
        if (last_lane && !protected_worker.empty() &&
            std::find(shareable_bulk.begin(), shareable_bulk.end(), upstream) != shareable_bulk.end()) {
          if (protected_active || burst_interval < service)
            wait = std::min(wait, service);
        }
      }
      if (upstream == protected_worker) {
        if (!last_lane)
          reservation_ms = std::clamp(prefill - protected_turn_ms, 0.0, protected_turn_ms);
        // Long decodes also share memory bandwidth. Estimate how much of
        // this job overlaps the next turn. No alternate decode sample is
        // needed. Avoid a charge for short prefix hits or expired bursts.
        const double interval = protected_active ? 0.0 : burst_interval;
        const double exposure = service - std::max(interval, protected_turn_ms);
        if (prefill > protected_turn_ms && exposure > 0) {
          // Occupying the final lane exposes both jobs and the prefill
          // to competition. Bound the premium by one overlapping pair.
          const double contention = last_lane
              ? 2 * exposure + std::min(prefill, exposure) : exposure;
          reservation_ms = std::max(reservation_ms, contention);
        }
        considered_reservation_ms = std::max(considered_reservation_ms, reservation_ms);
        wait += reservation_ms;
      }
      const auto uncertainty = verified_interactive && !calibrated && known == 0
                                   ? service / static_cast<double>(slots) : 0.0;
      legacy_cost = service + wait + uncertainty;
      if (idle && calibrated && (!idle_cost || legacy_cost < *idle_cost)) idle_cost = legacy_cost;
    } else if (model_work) {
      const auto without_queue = cost_profile_.Predict(
          upstream, *model_work, verified_background, false, 0, service, 0);
      service = without_queue.finish_ms;
      wait = (pending ? EstimateWait(found->second, parallel_slots, now, service) : 0) +
             (active - pending) * service;
    }
    const double prediction_wait = wait - reservation_ms;
    std::optional<ModelForecast> forecast;
    if (model_work) {
      const auto first = calibrated_speed && prefill > 0
          ? prefill + calibrated_speed->proxy_ms + calibrated_speed->decode_ms_per_token : 0;
      forecast = cost_profile_.Predict(upstream, *model_work, verified_background,
                                      known > 0, prediction_wait, service, first);
    }
    const bool idle_for_profile = live && allow_affinity ? idle : active == 0;
    std::optional<bool> idle_prefix_hit;
    if (verified_interactive && allow_affinity && idle && heavy_background != true)
      idle_prefix_hit = substantial_prefix(known);
    const auto candidate = [&] {
      return Alternative{upstream, match, forecast, idle_prefix_hit, service, prefill,
                         wait, prediction_wait, legacy_cost};
    };
    if (idle_prefix_hit == true && (!idle_prefix || (measured ? legacy_cost < idle_prefix->cost
                                                             : known > idle_prefix->match.bytes))) {
      idle_prefix = candidate();
    }
    if (forecast && rank_by_profile && idle_for_profile && calibrated_forecast(*forecast)) {
      const double score = tail(*forecast) + reservation_ms;
      if (score < alternative_score) {
        alternative = candidate();
        alternative_score = score;
      }
    }
    const bool baseline_route = upstream == baseline_upstream;
    if (!baseline_route && !baseline_upstream.empty() && chosen == baseline_upstream) continue;
    if (!baseline_route && measured) {
      // Prefer free compute for a cold, verified turn within a small
      // measured cost difference. A useful warm prefix or a materially
      // faster device still uses the normal ranking.
      const double near = std::min(300.0, std::min(legacy_cost, best_cost) * 0.1);
      const bool heavy_tiebreak = heavy_background && selected_heavy_background &&
          heavy_background != selected_heavy_background && known == 0 &&
          selected_prefix.bytes == 0 && std::abs(legacy_cost - best_cost) <= near;
      if (heavy_tiebreak ? *heavy_background
                        : legacy_cost > best_cost ||
                          (legacy_cost == best_cost && (!calibrated || best_calibrated))) continue;
      best_calibrated = calibrated;
      best_cost = legacy_cost;
    } else if (!baseline_route) {
      // A bulk prefill can occupy compute even when a KV slot is free.
      // Before calibration, prefer a known noncompeting replica, then a prefix.
      if (!chosen.empty() && blocking_prefill > best_blocking_prefill) continue;
      const bool equal_contention = blocking_prefill == best_blocking_prefill;
      if (equal_contention && (known < best_prefix ||
          (known == best_prefix && active >= least_open))) {
        if (known == best_prefix && active == least_open) ++best_ties;
        continue;
      }
      best_blocking_prefill = blocking_prefill;
      best_ties = 1;
      least_open = active;
      best_prefix = known;
    }
    chosen = upstream;
    selected_service = service;
    selected_prefill = prefill;
    selected_wait = wait;
    selected_overlap = overlap;
    selected_heavy_background = heavy_background;
    selected_prefix = match;
    selected_forecast = forecast;
    selected_prediction_wait_ms = prediction_wait;
    selected_idle = idle_for_profile;
    selected_idle_prefix_hit = idle_prefix_hit;
    if (measured) best_cost = legacy_cost;
  }

  const auto select_alternative = [&](const Alternative& candidate, bool from_profile) {
    chosen = candidate.worker;
    selected_prefix = candidate.match;
    selected_forecast = candidate.forecast;
    selected_idle_prefix_hit = candidate.idle_prefix_hit;
    selected_wait = candidate.wait;
    selected_prediction_wait_ms = candidate.prediction_wait;
    selected_prefill = candidate.prefill;
    selected_service = candidate.service;
    selected_overlap = false;
    best_ties = 0;
    if (estimate) estimate->profile_selected = from_profile;
    if (measured) best_cost = candidate.cost;
  };
  const auto minimum_gain = [](double baseline) { return std::max(10.0, baseline * 0.15); };
  // Keep the normal route unless comparable idle profiles show a clear
  // gain after the candidate's tail error and any competing work.
  if (alternative && selected_forecast && selected_idle && calibrated_forecast(*selected_forecast) &&
      alternative->worker != chosen) {
    const double baseline = uses_first(*selected_forecast) ? *selected_forecast->first_ms
                                                           : selected_forecast->finish_ms;
    if (alternative_score + minimum_gain(baseline) < baseline &&
        alternative->forecast->finish_tail_ms <= selected_forecast->finish_tail_ms * 1.05) {
      select_alternative(*alternative, true);
    }
  }

  // Keep a substantial live prefix while both routes are idle. Completion
  // estimates can favor a faster decoder even when it must repeat prefill.
  // Only first text observed on idle routes can establish a cold advantage.
  if (baseline_upstream.empty() && idle_prefix && selected_idle_prefix_hit == false) {
    const auto idle_first = [&](const std::string& worker, bool warm) -> std::optional<double> {
      if (!model_work || model_work->workload != ModelWorkload::Text || !model_work->streaming)
        return std::nullopt;
      const auto speed = speeds_.find(worker);
      if (speed == speeds_.end()) return std::nullopt;
      const auto size = speed->second.idle_first_text.find(model_work->size_class);
      if (size == speed->second.idle_first_text.end()) return std::nullopt;
      const auto& sample = size->second[warm];
      return sample.count >= kRankingSamples ? std::optional(sample.ms) : std::nullopt;
    };
    const auto cold_first = idle_first(chosen, false);
    const auto warm_first = idle_first(idle_prefix->worker, true);
    if (!cold_first || !warm_first || *cold_first + minimum_gain(*warm_first) >= *warm_first)
      select_alternative(*idle_prefix, false);
  }

  std::optional<bool> shadow_contains;
  if (live && !live->adaptive && !live->shortlist.empty() && !chosen.empty()) {
    shadow_contains = std::find(live->shortlist.begin(), live->shortlist.end(), chosen) != live->shortlist.end();
    if (!observe) {
      ++probe_metrics_.shadow_compared;
      if (!*shadow_contains) ++probe_metrics_.shadow_missed;
    }
  }
  if (estimate != nullptr) {
    estimate->shadow_contains_chosen = shadow_contains;
    estimate->shortlist_fallback = shortlist_fallback;
    estimate->prefix_bytes = selected_prefix.bytes;
    estimate->service_ms = selected_service;
    estimate->wait_ms = selected_wait;
    estimate->idle_cost_ms = idle_cost;
    estimate->reserved_compute_ms = considered_reservation_ms;
    estimate->prediction_wait_ms = selected_prediction_wait_ms;
    estimate->warm = selected_prefix.bytes > 0;
    estimate->background = verified_background;
    estimate->timed_out_workers_skipped = considered.size() - routable.size();
    estimate->forecast = selected_forecast;
    estimate->idle_prefix_hit = selected_idle_prefix_hit;
    if (measured && !chosen.empty()) estimate->cost_ms = best_cost;
  }
  if (observe || chosen.empty()) return chosen;
  Work work{++next_ticket_, now, selected_service, selected_prefill, total_bytes,
            total_bytes - selected_prefix.bytes, bucket, {}, slots,
            interactive_cold_order && selected_prefix.bytes == 0 && best_ties > 1,
            verified_background, verified_interactive, selected_overlap, {}};
  if (ticket != nullptr) *ticket = work.ticket;
  if (allow_affinity && !live) {
    const auto count = std::min(points.size(), capacity_);
    work.hashes.reserve(count);
    for (std::size_t i = 0; i < count; ++i) work.hashes.push_back(points[i].hash);
  }
  if (allow_affinity && require_signed_scope && live && live->contains(chosen)) {
    const auto count = std::min(points.size(), capacity_);
    work.probe_hashes.reserve(count);
    for (std::size_t i = 0; i < count; ++i) work.probe_hashes.push_back(points[i].hash);
  }
  auto& running = open_[chosen];
  if (auto recent = history_.find(chosen); !live && recent != history_.end()) {
    auto& entries = recent->second;
    if (selected_prefix.bytes != 0)
      entries.erase(entries.begin() + selected_prefix.index);
    // Reserve room while the request is in flight. If it fails, do not
    // restore hints whose resident KV it may have overwritten.
    while (!entries.empty() && entries.size() + running.size() >= slots)
      entries.pop_front();
  }
  running.push_back(std::move(work));
  return chosen;
}

void ReplicaAffinityRouter::ObserveExecution(
    const std::string& upstream, const ModelWork& work, const RouteEstimate& estimate,
    const ModelExecution& execution) {
  if (!estimate.forecast) return;
  const std::lock_guard lock(mutex_);
  cost_profile_.Observe(upstream, work, estimate.background, estimate.warm,
                        estimate.prediction_wait_ms, *estimate.forecast, execution);
  const auto first_ms = execution.first_ms.value_or(0);
  if (estimate.idle_prefix_hit && work.workload == ModelWorkload::Text && work.streaming &&
      std::isfinite(first_ms) && first_ms > 0 && first_ms <= execution.finish_ms &&
      std::isfinite(execution.finish_ms)) {
    auto& sample = speeds_[upstream].idle_first_text[work.size_class][*estimate.idle_prefix_hit];
    sample.ms = Mean(sample.ms, first_ms);
    sample.count = std::min(sample.count + 1, ReplicaCostProfile::kRankingSamples);
  }
}

void ReplicaAffinityRouter::Release(const std::string& upstream,
                                    std::uint64_t ticket, bool keep_prefix) {
  const std::lock_guard lock(mutex_);
  const auto found = open_.find(upstream);
  if (found == open_.end()) return;
  auto& work = found->second;
  const auto completed = std::find_if(work.begin(), work.end(),
                                      [&](const auto& pending) {
                                        return ticket == 0 || pending.ticket == ticket;
                                      });
  if (completed == work.end()) return;
  // Failure, a warm result or a single eligible worker consumes no cold tie.
  if (keep_prefix && completed->advance_cold_interactive) ++cold_interactive_turn_;
  if (keep_prefix && !completed->hashes.empty()) {
    auto& recent = history_[upstream];
    const auto slots = completed->slots;
    recent.push_back(std::move(completed->hashes));
    while (recent.size() + std::min(work.size() - 1, slots - 1) > slots)
      recent.pop_front();
  }
  if (!completed->probe_hashes.empty()) {
    const auto slots = completed->slots;
    if (keep_prefix) probe_history_[upstream].push_back(std::move(completed->probe_hashes));
    if (const auto prior = probe_history_.find(upstream); prior != probe_history_.end()) {
      auto& recent = prior->second;
      while (recent.size() + std::min(work.size() - 1, slots - 1) > slots)
        recent.pop_front();
    }
  }
  work.erase(completed);
  if (work.empty()) open_.erase(found);
}

}  // namespace naim::infer
