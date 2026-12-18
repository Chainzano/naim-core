#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <nlohmann/json.hpp>
#include <string_view>
#include <utility>
#include <vector>

namespace naim::controller {
inline nlohmann::json EmptyInteractionModelMetrics() {
  return {{"prompt_eval_ms", nullptr},
          {"generation_ms", nullptr},
          {"queue_wait_ms", nullptr},
          {"processed_prompt_tokens", nullptr},
          {"cached_prompt_tokens", nullptr}};
}
inline bool ValidInteractionMetric(const nlohmann::json &value, bool integer) {
  return value.is_number() && (!integer || value.is_number_integer()) &&
         std::isfinite(value.get<long double>()) && value >= 0 &&
         value.get<long double>() <=
             static_cast<long double>(std::numeric_limits<std::int64_t>::max());
}
// Only engine counters are accepted. Missing measurements remain unknown.
inline nlohmann::json
ReadInteractionModelMetrics(const nlohmann::json &payload) {
  auto metrics = EmptyInteractionModelMetrics();
  if (!payload.is_object())
    return nullptr;
  const auto timings = payload.value("timings", nlohmann::json{});
  if (timings.is_object()) {
    for (const auto &[source, target] :
         {std::pair{"prompt_ms", "prompt_eval_ms"},
          {"predicted_ms", "generation_ms"},
          {"queue_ms", "queue_wait_ms"},
          {"prompt_n", "processed_prompt_tokens"},
          {"cache_n", "cached_prompt_tokens"}}) {
      const auto value = timings.value(source, nlohmann::json{});
      if (ValidInteractionMetric(value,
                                 std::string_view(target).ends_with("_tokens")))
        metrics[target] = value;
    }
  }
  const auto usage = payload.value("usage", nlohmann::json{});
  if (usage.is_object()) {
    const auto details = usage.value("prompt_tokens_details", nlohmann::json{});
    if (details.is_object() && metrics.at("cached_prompt_tokens").is_null()) {
      const auto cached = details.value("cached_tokens", nlohmann::json{});
      if (ValidInteractionMetric(cached, true))
        metrics["cached_prompt_tokens"] = cached;
    }
    const auto total = usage.value("prompt_tokens", nlohmann::json{});
    if (ValidInteractionMetric(total, true)) {
      auto &processed = metrics["processed_prompt_tokens"];
      auto &cached = metrics["cached_prompt_tokens"];
      if (processed.is_null() && !cached.is_null() && cached <= total)
        processed = total.get<std::int64_t>() - cached.get<std::int64_t>();
      if (cached.is_null() && !processed.is_null() && processed <= total)
        cached = total.get<std::int64_t>() - processed.get<std::int64_t>();
    }
  }
  for (const auto &value : metrics)
    if (!value.is_null())
      return metrics;
  return nullptr;
}
inline void MergeInteractionModelMetrics(nlohmann::json &target,
                                         const nlohmann::json &source) {
  if (!source.is_object())
    return;
  if (!target.is_object())
    target = EmptyInteractionModelMetrics();
  for (const auto &[key, value] : source.items())
    if (!value.is_null())
      target[key] = value;
}
inline nlohmann::json
SumInteractionModelMetrics(const std::vector<nlohmann::json> &parts) {
  auto result = EmptyInteractionModelMetrics();
  bool known = false;
  for (auto &[key, value] : result.items()) {
    long double total = 0;
    bool complete = !parts.empty();
    const bool integer = std::string_view(key).ends_with("_tokens");
    for (const auto &part : parts) {
      const auto metric = part.is_object() ? part.value(key, nlohmann::json{})
                                           : nlohmann::json{};
      if (!ValidInteractionMetric(metric, integer)) {
        complete = false;
        break;
      }
      total += metric.get<long double>();
    }
    if (complete && total <= static_cast<long double>(
                                 std::numeric_limits<std::int64_t>::max())) {
      value = integer ? nlohmann::json(static_cast<std::int64_t>(total))
                      : nlohmann::json(static_cast<double>(total));
      known = true;
    }
  }
  return known ? result : nlohmann::json{};
}
} // namespace naim::controller
