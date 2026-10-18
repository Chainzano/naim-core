#include "app/hostd_training_gpu_lease.h"
#include <stdexcept>

int hostd_training_gpu_lease_tests() {
  using naim::hostd::TrainingGpuMilliseconds;
  nlohmann::json state = {{"StartedAt", "2026-10-18T01:02:03.123456789Z"},
                          {"FinishedAt", "2026-10-18T01:02:04.123456790Z"},
                          {"Running", false}};
  if (TrainingGpuMilliseconds(state, 2, 0) != 2001)
    throw std::runtime_error(
        "GPU allocation did not charge all devices with integer rounding.");
  state["FinishedAt"] = "2026-10-18T01:02:04.123456789Z";
  if (TrainingGpuMilliseconds(state, 2, 0) != 2000)
    throw std::runtime_error(
        "Result publication time changed the final allocation charge.");
  state["Running"] = true;
  if (TrainingGpuMilliseconds(state, 2, 1792285324123456789LL) != 2000)
    throw std::runtime_error("Live allocation used the finished timestamp.");
  for (const auto &bad :
       {"0001-01-01T00:00:00Z", "invalid", "2026-10-18T01:02:03.badZ"}) {
    state["StartedAt"] = bad;
    bool rejected = false;
    try {
      TrainingGpuMilliseconds(state, 1, 0);
    } catch (const std::exception &) {
      rejected = true;
    }
    if (!rejected)
      throw std::runtime_error(
          "An invalid GPU allocation timestamp was accepted.");
  }
  state = {{"Status", "created"}, {"Running", false},
           {"StartedAt", "0001-01-01T00:00:00Z"},
           {"FinishedAt", "0001-01-01T00:00:00Z"}};
  if (TrainingGpuMilliseconds(state, 2, 0) != 0)
    throw std::runtime_error("A container that never started consumed GPU time.");
  for (const auto &status : {"exited", "dead", "running", "unknown"}) {
    state["Status"] = status;
    bool rejected = false;
    try {
      TrainingGpuMilliseconds(state, 2, 0);
    } catch (const std::exception &) {
      rejected = true;
    }
    if (!rejected)
      throw std::runtime_error(
          "An uncertain container state returned an active GPU reservation.");
  }
  return 0;
}
