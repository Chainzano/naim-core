#include "naim/host/app/hostd_training_gpu_lease.h"
#include "naim/security/crypto_utils.h"

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace naim::hostd {
namespace {
std::int64_t MonotonicMilliseconds() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
std::int64_t Timestamp(const std::string &value) {
  // Docker uses RFC3339 UTC with at most nine fractional digits.
  if (value.size() < 20 || value.back() != 'Z' || value.substr(0, 4) == "0001")
    throw std::runtime_error(
        "The GPU container has no confirmed allocation timestamp.");
  std::tm fields{};
  std::istringstream input(value.substr(0, 19));
  input >> std::get_time(&fields, "%Y-%m-%dT%H:%M:%S");
  if (input.fail())
    throw std::runtime_error("The GPU container timestamp is invalid.");
#ifdef _WIN32
  const auto seconds = _mkgmtime(&fields);
#else
  const auto seconds = timegm(&fields);
#endif
  if (seconds < 0 || seconds > 8000000000LL)
    throw std::runtime_error(
        "The GPU container timestamp is outside its valid range.");
  std::int64_t fraction = 0;
  if (value.size() != 20) {
    const auto digits = value.substr(20, value.size() - 21);
    if (value[19] != '.' || digits.empty() || digits.size() > 9)
      throw std::runtime_error(
          "The GPU container timestamp fraction is invalid.");
    for (const unsigned char digit : digits) {
      if (digit < '0' || digit > '9')
        throw std::runtime_error(
            "The GPU container timestamp fraction is invalid.");
      fraction = fraction * 10 + digit - '0';
    }
    for (auto size = digits.size(); size < 9; ++size)
      fraction *= 10;
  }
  return static_cast<std::int64_t>(seconds) * 1000000000LL + fraction;
}
} // namespace

std::int64_t TrainingGpuMilliseconds(const nlohmann::json &state, int count,
                                     std::int64_t now_ns) {
  if (count <= 0 || count > 1024)
    throw std::runtime_error("The GPU container has an invalid device count.");
  const bool running = state.at("Running").get<bool>();
  if (!running && state.value("Status", std::string{}) == "created" &&
      state.value("StartedAt", std::string{}) == "0001-01-01T00:00:00Z" &&
      state.value("FinishedAt", std::string{}) == "0001-01-01T00:00:00Z")
    return 0;
  const auto start = Timestamp(state.at("StartedAt"));
  const auto finish = running ? now_ns : Timestamp(state.at("FinishedAt"));
  const auto elapsed = finish - start;
  if (elapsed < 0 || elapsed > 3600000000000000000LL / count)
    throw std::runtime_error("The GPU allocation duration requires review.");
  return (elapsed * count + (running ? 0 : 999999)) / 1000000;
}

void ActivateTrainingGpuLease(nlohmann::json &job, const std::string &node,
                              HostdBackend &backend, int assignment) {
  const auto &config = job.at("training_config");
  const auto before = MonotonicMilliseconds();
  const auto lease = backend
                         .ExchangeTrainingBudget(
                             node, {{"action", "activate"},
                                    {"assignment_id", assignment},
                                    {"lease_id", config.at("gpu_lease_id")}})
                         .at("lease");
  if (lease.at("id") != config.at("gpu_lease_id") ||
      lease.at("assignment_id") != assignment ||
      lease.at("node_name") != node || lease.at("state") != "active" ||
      lease.at("gpu_count") != config.at("gpu_ids").size())
    throw std::runtime_error(
        "The activated GPU lease does not match this assignment.");
  const auto after = MonotonicMilliseconds();
  const auto remaining = lease.at("deadline_ms").get<std::int64_t>() -
                         lease.at("server_now_ms").get<std::int64_t>() -
                         (after - before) - 1000;
  if (remaining < 5000)
    throw std::runtime_error(
        "The remaining GPU lease window is too short to start.");
  std::ifstream boot("/proc/sys/kernel/random/boot_id");
  std::string boot_id;
  if (!std::getline(boot, boot_id) || boot_id.empty())
    throw std::runtime_error("The GPU lease requires a Linux boot identity.");
  job["gpu_lease_deadline_monotonic_ms"] = after + remaining;
  job["gpu_lease_boot_id"] = boot_id;
}

void ReportTrainingGpuLease(const nlohmann::json &job,
                            const nlohmann::json &state,
                            const std::string &node, HostdBackend &backend,
                            int assignment) {
  const auto &config = job.at("training_config");
  if (!config.contains("gpu_lease_id"))
    return;
  const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  const bool running = state.at("Running").get<bool>();
  nlohmann::json receipt = {
      {"action", running ? "observe" : "settle"},
      {"assignment_id", assignment},
      {"lease_id", config.at("gpu_lease_id")},
      {"gpu_ms",
       TrainingGpuMilliseconds(state, config.at("gpu_ids").size(), now)}};
  if (!running) {
    const auto path =
        std::filesystem::path(job.at("output_root").get<std::string>()) /
        "reports" / ("gpu-receipt-" + std::to_string(assignment) + ".json");
    const auto fingerprint = receipt.dump() + state.at("StartedAt").dump() +
                             state.at("FinishedAt").dump();
    receipt["receipt_id"] = naim::ComputeSha256Hex(fingerprint);
    const bool recorded = std::filesystem::exists(path);
    if (recorded) {
      std::ifstream input(path);
      nlohmann::json saved;
      input >> saved;
      if (saved != receipt)
        throw std::runtime_error(
            "The final GPU receipt changed. Keep the reservation for review.");
    }
    QueueTrainingGpuReceipt(
        job.at("_training_path_context").at("state_root").get<std::string>(),
        node, receipt);
    if (!recorded) {
      std::filesystem::create_directories(path.parent_path());
      {
        std::ofstream output(path.string() + ".tmp");
        output << receipt.dump() << '\n';
        if (!output)
          throw std::runtime_error(
              "Cannot save the final GPU allocation receipt.");
      }
      std::filesystem::rename(path.string() + ".tmp", path);
    }
  }
  if (running) {
    backend.ExchangeTrainingBudget(node, receipt);
  } else {
    SendTrainingGpuReceipt(
        job.at("_training_path_context").at("state_root").get<std::string>(),
        node, receipt, [&](const auto &value) {
          return backend.ExchangeTrainingBudget(node, value);
        });
  }
}
} // namespace naim::hostd
