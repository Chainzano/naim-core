#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace naim::infer {

enum class ModelWorkload { Text, Embedding, Rerank, Image, Audio };

struct ModelWork {
  ModelWorkload workload;
  std::size_t size_class = 0;
  bool streaming = false;
};

std::optional<ModelWork> DescribeModelWork(std::string_view path, const std::string& body);
std::string_view ModelWorkloadName(ModelWorkload workload);
bool AdaptiveModelCostEnabled();

struct ModelForecast {
  double finish_ms = 0;
  double finish_tail_ms = 0;
  std::optional<double> first_ms;
  std::optional<double> first_tail_ms;
  std::size_t samples = 0;
  std::size_t first_samples = 0;
};

struct ModelExecution {
  double finish_ms = 0;
  std::optional<double> first_ms;
};

// One instance belongs to one model gateway. Access is serialized by the
// replica router. Profiles never use client-controlled identifiers as keys.
class ReplicaCostProfile {
 public:
  static constexpr std::size_t kMinSamples = 3;
  static constexpr std::size_t kRankingSamples = 8;

  ModelForecast Predict(const std::string& worker, const ModelWork& work,
                        bool background, bool warm, double wait_ms,
                        double engine_finish_ms, double engine_first_ms) const;
  void Observe(const std::string& worker, const ModelWork& work, bool background,
               bool warm, double wait_ms, const ModelForecast& forecast,
               const ModelExecution& execution);

 private:
  struct Metric {
    double duration_ms = 0;
    std::array<double, 32> errors{};
    std::size_t count = 0;
    std::size_t next = 0;

    void Observe(double duration, double error);
    double TailError() const;
  };
  struct Profile {
    Metric finish;
    Metric first;
  };
  static std::uint32_t Key(const ModelWork& work, bool background, bool warm);

  std::unordered_map<std::string, std::unordered_map<std::uint32_t, Profile>> workers_;
};

}  // namespace naim::infer
