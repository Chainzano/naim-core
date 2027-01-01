#include "naim/runtime/infer/runtime/replica_cost_profile.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>

#include <nlohmann/json.hpp>

namespace naim::infer {
namespace {

double Limit(const nlohmann::json& request, const char* key,
             double fallback, double maximum) {
  const auto field = request.find(key);
  if (field == request.end() || !field->is_number()) return fallback;
  const auto value = field->get<double>();
  return std::isfinite(value) && value > 0 ? std::min(value, maximum) : fallback;
}

std::pair<double, double> ImageDimensions(const nlohmann::json& request) {
  double width = 1024;
  double height = 1024;
  const auto size = request.find("size");
  if (size != request.end() && size->is_string()) {
    const auto& text = size->get_ref<const std::string&>();
    const auto split = text.find('x');
    if (split != std::string::npos) {
      const auto end = text.data() + text.size();
      const auto middle = text.data() + split;
      unsigned int w = 0;
      unsigned int h = 0;
      if (std::from_chars(text.data(), middle, w).ptr == middle &&
          std::from_chars(middle + 1, end, h).ptr == end && w > 0 && h > 0) {
        width = std::min(w, 8192u);
        height = std::min(h, 8192u);
      }
    }
  }
  return {Limit(request, "width", width, 8192), Limit(request, "height", height, 8192)};
}

double ColdPrior(ModelWorkload workload) {
  switch (workload) {
    case ModelWorkload::Text: return 1000;
    case ModelWorkload::Embedding: return 500;
    case ModelWorkload::Rerank: return 500;
    case ModelWorkload::Image: return 15000;
    case ModelWorkload::Audio: return 5000;
  }
  return 1000;
}

}  // namespace

std::optional<ModelWork> DescribeModelWork(std::string_view path, const std::string& body) {
  path = path.substr(0, path.find('?'));
  ModelWorkload workload;
  if (path == "/v1/chat/completions" || path == "/v1/chat/completions/dispatch/prepare" ||
      path == "/v1/completions" || path == "/completion") {
    workload = ModelWorkload::Text;
  } else if (path == "/v1/embeddings" || path == "/embedding") {
    workload = ModelWorkload::Embedding;
  } else if (path == "/v1/rerank" || path == "/reranking") {
    workload = ModelWorkload::Rerank;
  } else if (path.starts_with("/v1/images/")) {
    workload = ModelWorkload::Image;
  } else if (path.starts_with("/v1/audio/")) {
    workload = ModelWorkload::Audio;
  } else {
    return std::nullopt;
  }

  auto units = static_cast<double>(body.size()) / 1024;
  bool streaming = false;
  const auto payload = nlohmann::json::parse(body, nullptr, false);
  if (payload.is_object()) {
    streaming = payload.contains("stream") && payload.at("stream") == true;
    if (workload == ModelWorkload::Text) {
      units += Limit(payload, "max_completion_tokens",
                     Limit(payload, "max_tokens", 128, 65536), 65536) / 128;
    } else if (workload == ModelWorkload::Image) {
      const auto [width, height] = ImageDimensions(payload);
      const auto steps = Limit(payload, "steps",
                              Limit(payload, "num_inference_steps", 20, 200), 200);
      units = width * height / (1024 * 1024) * steps / 20 *
              Limit(payload, "n", 1, 16);
    }
  }
  const auto size_class = std::bit_width(static_cast<std::size_t>(
      std::clamp(units, 1.0, 65535.0))) - 1;
  return ModelWork{workload, static_cast<std::size_t>(size_class), streaming};
}

std::string_view ModelWorkloadName(ModelWorkload workload) {
  switch (workload) {
    case ModelWorkload::Text: return "text";
    case ModelWorkload::Embedding: return "embedding";
    case ModelWorkload::Rerank: return "rerank";
    case ModelWorkload::Image: return "image";
    case ModelWorkload::Audio: return "audio";
  }
  return "unknown";
}

bool AdaptiveModelCostEnabled() {
  const auto* value = std::getenv("NAIM_INFER_MODEL_COST_MODE");
  return value && std::string_view(value) == "adaptive";
}

std::uint32_t ReplicaCostProfile::Key(const ModelWork& work, bool background, bool warm) {
  return (static_cast<std::uint32_t>(work.workload) << 7) |
         (static_cast<std::uint32_t>(work.size_class) << 3) |
         (static_cast<std::uint32_t>(background) << 2) |
         (static_cast<std::uint32_t>(warm) << 1) |
         static_cast<std::uint32_t>(work.streaming);
}

void ReplicaCostProfile::Metric::Observe(double duration, double error) {
  duration_ms = count == 0 ? duration : duration_ms + 0.3 * (duration - duration_ms);
  errors[next] = std::max(0.0, error);
  next = (next + 1) % errors.size();
  count = std::min(count + 1, errors.size());
}

double ReplicaCostProfile::Metric::TailError() const {
  if (count < kMinSamples) return 0;
  auto sorted = errors;
  const auto percentile = (count * 95 + 99) / 100 - 1;
  std::nth_element(sorted.begin(), sorted.begin() + percentile, sorted.begin() + count);
  return sorted[percentile];
}

ModelForecast ReplicaCostProfile::Predict(
    const std::string& worker, const ModelWork& work, bool background, bool warm,
    double wait_ms, double engine_finish_ms, double engine_first_ms) const {
  const Profile* sample = nullptr;
  if (const auto found = workers_.find(worker); found != workers_.end()) {
    if (const auto exact = found->second.find(Key(work, background, warm));
        exact != found->second.end()) sample = &exact->second;
  }

  const auto finish = engine_finish_ms > 0
      ? engine_finish_ms : ColdPrior(work.workload) * (1 + work.size_class * 0.5);
  ModelForecast result;
  result.samples = sample ? sample->finish.count : 0;
  const bool measured = result.samples >= kMinSamples;
  result.finish_ms = wait_ms + (measured ? sample->finish.duration_ms : finish);
  result.finish_tail_ms = result.finish_ms +
      (measured ? sample->finish.TailError() : finish / 2);
  if (work.workload == ModelWorkload::Text && work.streaming) {
    result.first_samples = sample ? sample->first.count : 0;
    const bool first_measured = result.first_samples >= kMinSamples;
    const auto first = engine_first_ms > 0 ? engine_first_ms : finish;
    result.first_ms = std::min(result.finish_ms,
        wait_ms + (first_measured ? sample->first.duration_ms : first));
    result.first_tail_ms = std::min(result.finish_tail_ms, *result.first_ms +
        (first_measured ? sample->first.TailError() : first / 2));
  }
  return result;
}

void ReplicaCostProfile::Observe(
    const std::string& worker, const ModelWork& work, bool background, bool warm,
    double wait_ms, const ModelForecast& forecast, const ModelExecution& execution) {
  if (!std::isfinite(execution.finish_ms) || execution.finish_ms <= 0) return;
  auto& profile = workers_[worker][Key(work, background, warm)];
  profile.finish.Observe(std::max(1.0, execution.finish_ms - wait_ms),
                         execution.finish_ms - forecast.finish_ms);
  if (forecast.first_ms && execution.first_ms && std::isfinite(*execution.first_ms) &&
      *execution.first_ms > 0 && *execution.first_ms <= execution.finish_ms) {
    profile.first.Observe(std::max(1.0, *execution.first_ms - wait_ms),
                         *execution.first_ms - *forecast.first_ms);
  }
}

}  // namespace naim::infer
