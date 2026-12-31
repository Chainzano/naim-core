#include "naim/runtime/worker/worker_status_service.h"

#include "naim/runtime/runtime_status.h"

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <system_error>
#include <unistd.h>

namespace fs = std::filesystem;

namespace naim::worker {

std::string WorkerStatusService::CurrentTimestamp() const {
  const auto now = std::chrono::system_clock::now();
  const std::time_t time = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
  gmtime_r(&time, &tm);
  std::ostringstream out;
  out << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
  return out.str();
}

void WorkerStatusService::MarkStarting(
    const WorkerConfig& config,
    const std::string& started_at,
    const std::optional<std::string>& model_path) const {
  TouchReadyFile(config.ready_path, false);
  WriteStatus(
      BuildStatus(config, "starting", false, started_at, CurrentTimestamp(), model_path.value_or("")),
      config.status_path);
}

void WorkerStatusService::MarkWaitingForModel(
    const WorkerConfig& config,
    const std::string& started_at,
    const std::optional<std::string>& model_path) const {
  TouchReadyFile(config.ready_path, false);
  WriteStatus(
      BuildStatus(config, "waiting-for-model", false, started_at, "", model_path.value_or("")),
      config.status_path);
}

void WorkerStatusService::MarkRunning(
    const WorkerConfig& config,
    const std::string& started_at,
    const std::string& model_path,
    int engine_pid) const {
  TouchReadyFile(config.ready_path, true);
  auto status = BuildStatus(config, "running", true, started_at, CurrentTimestamp(), model_path);
  if (engine_pid > 0) {
    status.engine_pid = engine_pid;
  }
  WriteStatus(status, config.status_path);
}

void WorkerStatusService::MarkFailed(
    const WorkerConfig& config,
    const std::string& started_at,
    const std::optional<std::string>& model_path) const {
  TouchReadyFile(config.ready_path, false);
  WriteStatus(
      BuildStatus(
          config,
          "failed",
          false,
          started_at,
          CurrentTimestamp(),
          model_path.value_or("")),
      config.status_path);
}

void WorkerStatusService::MarkStopped(
    const WorkerConfig& config,
    const std::string& started_at,
    const std::optional<std::string>& model_path) const {
  TouchReadyFile(config.ready_path, false);
  WriteStatus(
      BuildStatus(
          config,
          "stopped",
          false,
          started_at,
          CurrentTimestamp(),
          model_path.value_or("")),
      config.status_path);
}

void WorkerStatusService::TouchReadyFile(const std::string& path, bool ready) {
  const fs::path ready_path(path);
  if (ready) {
    fs::create_directories(ready_path.parent_path());
    std::ofstream(ready_path) << "ready\n";
  } else {
    std::error_code error;
    fs::remove(ready_path, error);
  }
}

naim::RuntimeStatus WorkerStatusService::BuildStatus(
    const WorkerConfig& config,
    const std::string& phase,
    bool ready,
    const std::string& started_at,
    const std::string& last_activity_at,
    const std::string& model_path) {
  naim::RuntimeStatus status;
  status.plane_name = config.plane_name;
  status.control_root = config.control_root;
  status.instance_name = config.instance_name;
  status.instance_role = config.instance_role;
  status.node_name = config.node_name;
  status.runtime_backend = config.boot_mode == "llama-local" ? "llama-local" : "naim-worker";
  status.runtime_phase = phase;
  status.runtime_pid = static_cast<int>(getpid());
  status.engine_pid = static_cast<int>(getpid());
  status.started_at = started_at;
  status.last_activity_at = last_activity_at;
  status.model_path = model_path;
  status.cached_local_model_path = model_path;
  status.gpu_device = config.gpu_device;
  status.enabled_gpu_nodes = config.gpu_device.empty() ? 0 : 1;
  status.ready = ready;
  status.inference_ready = ready;
  status.launch_ready = ready;
  return status;
}

void WorkerStatusService::WriteStatus(
    const naim::RuntimeStatus& status,
    const std::string& path) {
  naim::SaveRuntimeStatusJson(status, path);
}

}  // namespace naim::worker
