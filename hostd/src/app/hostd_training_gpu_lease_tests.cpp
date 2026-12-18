#include "naim/host/app/hostd_training_gpu_lease.h"
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <sys/stat.h>

namespace {
void CheckDurableReceipts() {
  using namespace naim::hostd;
  using Json = nlohmann::json;
  namespace fs = std::filesystem;
  const auto state =
      fs::temp_directory_path() /
      ("naim-gpu-receipts-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(state);
  const auto check = [](bool value, const char *message) {
    if (!value)
      throw std::runtime_error(message);
  };
  const auto rejects = [&](auto operation, const char *message) {
    bool failed = false;
    try {
      operation();
    } catch (const std::exception &) {
      failed = true;
    }
    check(failed, message);
  };
  Json job = {{"_training_path_context", {{"state_root", state.string()}}},
              {"training_config", {{"gpu_lease_id", "lease"}}}};
  int deliveries = 0;
  const TrainingGpuReceiptSender acknowledge = [&](const Json &receipt) {
    ++deliveries;
    return Json{{"lease",
                 {{"id", receipt.at("lease_id")},
                  {"node_name", "buildhost"},
                  {"state", "settled"},
                  {"assignment_id", receipt.at("assignment_id")},
                  {"charged_gpu_ms", receipt.at("gpu_ms")},
                  {"receipt_id", receipt.at("receipt_id")}}}};
  };
  try {
    // Simulate worker death after activation, before a Docker launch request.
    PrepareTrainingGpuLaunch(job, "buildhost", 42);
    const auto directory = state / "training-gpu-receipts";
    struct stat info{};
    check(stat(directory.c_str(), &info) == 0 && (info.st_mode & 0777) == 0700,
          "GPU receipts are outside the protected private directory");
    const auto path = fs::directory_iterator(directory)->path();
    check(stat(path.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600,
          "A GPU receipt is readable by other users");
    RetryTrainingGpuReceipts(state, "other-node", acknowledge);
    check(deliveries == 0 && fs::exists(path),
          "Another node delivered the receipt");
    rejects(
        [&] {
          RetryTrainingGpuReceipts(state, "buildhost", [](const Json &) -> Json {
            throw std::runtime_error("controller unavailable");
          });
        },
        "An unavailable controller acknowledged a GPU receipt");
    check(fs::exists(path), "A connection failure lost the GPU receipt");
    RetryTrainingGpuReceipts(state, "buildhost", [&](const Json &receipt) {
      check(receipt.at("action") == "release_unstarted" &&
                receipt.at("gpu_ms") == 0,
            "An unstarted worker charged GPU time");
      return acknowledge(receipt);
    });
    check(deliveries == 1 && !fs::exists(path),
          "The confirmed unstarted receipt stayed pending");
    RetryTrainingGpuReceipts(state, "buildhost", acknowledge);
    check(deliveries == 1, "A confirmed receipt was delivered again");

    PrepareTrainingGpuLaunch(job, "buildhost", 43);
    MarkTrainingGpuLaunchRequested(job, "buildhost", 43);
    // Docker may have started even if its command response was lost.
    RetryTrainingGpuReceipts(state, "buildhost", acknowledge);
    check(deliveries == 1, "An uncertain Docker launch returned GPU time");
    rejects([&] { PrepareTrainingGpuLaunch(job, "buildhost", 43); },
            "A recorded launch was overwritten by a second activation");
    Json final = {{"action", "settle"},
                  {"assignment_id", 43},
                  {"lease_id", "lease"},
                  {"gpu_ms", 1234},
                  {"receipt_id", "container-timestamps"}};
    QueueTrainingGpuReceipt(state, "buildhost", final);
    auto changed = final;
    changed["gpu_ms"] = 0;
    rejects([&] { QueueTrainingGpuReceipt(state, "buildhost", changed); },
            "A changed final GPU receipt replaced confirmed timestamps");
    rejects(
        [&] {
          RetryTrainingGpuReceipts(state, "buildhost", [&](const Json &receipt) {
            auto response = acknowledge(receipt);
            response["lease"]["charged_gpu_ms"] = 0;
            return response;
          });
        },
        "A mismatched controller acknowledgement removed the GPU receipt");
    check(!fs::is_empty(directory),
          "A rejected acknowledgement lost the GPU receipt");
    SendTrainingGpuReceipt(state, "buildhost", final, acknowledge);
    check(fs::is_empty(directory),
          "A final receipt was not confirmed after reconnection");

    // Corrupt entries must not prevent other valid receipts from being sent.
    PrepareTrainingGpuLaunch(job, "buildhost", 44);
    {
      std::ofstream broken(directory / "broken.json");
      broken << "invalid";
    }
    const auto before = deliveries;
    rejects([&] { RetryTrainingGpuReceipts(state, "buildhost", acknowledge); },
            "A corrupt private GPU receipt was silently discarded");
    check(deliveries == before + 1 && fs::exists(directory / "broken.json"),
          "A corrupt GPU receipt prevented unrelated receipt delivery");
  } catch (...) {
    fs::remove_all(state);
    throw;
  }
  fs::remove_all(state);
}
} // namespace

int hostd_training_gpu_lease_tests() {
  CheckDurableReceipts();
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
  state = {{"Status", "created"},
           {"Running", false},
           {"StartedAt", "0001-01-01T00:00:00Z"},
           {"FinishedAt", "0001-01-01T00:00:00Z"}};
  if (TrainingGpuMilliseconds(state, 2, 0) != 0)
    throw std::runtime_error(
        "A container that never started consumed GPU time.");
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
