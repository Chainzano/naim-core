#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::hostd {

// Raw JSONL remains on the worker and in its published archive. Forward a
// bounded view of repetitive file checks; retain metrics and diagnostics.
class HostdTrainingProgressSampler final {
public:
  bool ShouldForward(const std::string &stream, const nlohmann::json &event) {
    if (stream != "events" || !event.is_object() || !event.contains("phase") ||
        !event.at("phase").is_string() ||
        event.at("phase") != "verifying-inputs" || !event.contains("file") ||
        !event.contains("ts") || !event.at("ts").is_number_integer() ||
        event.contains("message") || event.contains("error_message") ||
        event.contains("severity") || event.contains("level")) {
      verification_bucket_.reset();
      return true;
    }
    const auto bucket = event.at("ts").get<std::int64_t>() / 2;
    if (verification_bucket_ == bucket)
      return false;
    verification_bucket_ = bucket;
    return true;
  }

private:
  std::optional<std::int64_t> verification_bucket_;
};

} // namespace naim::hostd
