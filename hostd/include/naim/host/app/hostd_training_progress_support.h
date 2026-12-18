#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::hostd {

// Raw JSONL stays on the worker. The controller receives a bounded view.
// Forward a bounded view of file checks; retain metrics and diagnostics.
class HostdTrainingProgressSampler final {
public:
  bool ShouldForward(const std::string &stream, const nlohmann::json &event) {
    if (stream != "events" || !event.is_object() || !event.contains("phase") ||
        !event.at("phase").is_string() ||
        event.at("phase") != "verifying-inputs" || !event.contains("file") ||
        !event.contains("ts") || !event.at("ts").is_number() ||
        event.contains("message") || event.contains("error_message") ||
        event.contains("severity") || event.contains("level")) {
      verification_bucket_.reset();
      return true;
    }
    const auto timestamp = event.at("ts").get<double>();
    if (!std::isfinite(timestamp) || timestamp < 0 ||
        timestamp >=
            static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
      verification_bucket_.reset();
      return true;
    }
    const auto bucket = static_cast<std::int64_t>(std::floor(timestamp / 2));
    if (verification_bucket_ == bucket)
      return false;
    verification_bucket_ = bucket;
    return true;
  }

private:
  std::optional<std::int64_t> verification_bucket_;
};

} // namespace naim::hostd
