#include "naim/host/app/hostd_local_runtime_state_support.h"

#include <algorithm>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "naim/core/platform_compat.h"
#include "naim/host/app/hostd_model_status_admission.h"
#include "naim/state/state_json.h"

namespace naim::hostd {

namespace {

const naim::InstanceSpec* ModelInstanceForNode(const naim::DesiredState& state, const std::string& node) {
  const auto found = std::find_if(state.instances.begin(), state.instances.end(), [&](const auto& value) {
    return value.role == naim::InstanceRole::Infer && value.node_name == node;
  });
  return found == state.instances.end() ? nullptr : &*found;
}

// The infer runtime writes this reason when the model does not fit in the GPUs.
constexpr const char* kGpuMemoryInsufficient = "gpu-memory-insufficient";
constexpr std::size_t kMaxFailureDetail = 2000;

// The time format of the runtime status (started_at). Only a failure of a
// launch after the wait started stops the wait: an old status file can still
// hold the failure of an earlier launch.
std::string UtcNowIso() {
  const std::time_t time = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm tm{};
  if (!naim::platform::GmTime(&time, &tm)) {
    return {};
  }
  std::ostringstream out;
  out << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
  return out.str();
}

}  // namespace

void HostdLocalRuntimeStateSupport::ThrowOnGpuMemoryFailure(
    const std::vector<naim::RuntimeProcessStatus>& statuses,
    const std::string& wait_started_at) const {
  for (const auto& status : statuses) {
    if (status.status_reason == kGpuMemoryInsufficient && status.started_at >= wait_started_at) {
      throw std::runtime_error(
          "instance '" + status.instance_name + "' cannot start: " +
          status.failure_detail.substr(0, kMaxFailureDetail));
    }
  }
}

HostdLocalRuntimeStateSupport::HostdLocalRuntimeStateSupport(
    const HostdDesiredStatePathSupport& desired_state_path_support,
    const HostdLocalStateRepository& local_state_repository,
    const HostdRuntimeTelemetrySupport& runtime_telemetry_support)
    : desired_state_path_support_(desired_state_path_support),
      local_state_repository_(local_state_repository),
      runtime_telemetry_support_(runtime_telemetry_support) {}

std::optional<naim::RuntimeStatus> HostdLocalRuntimeStateSupport::LoadLocalRuntimeStatus(
    const std::string& state_root,
    const std::string& node_name,
    const std::optional<std::string>& plane_name) const {
  if (plane_name.has_value()) {
    const auto local_state =
        local_state_repository_.LoadLocalAppliedState(state_root, node_name, plane_name);
    if (!local_state.has_value()) {
      return std::nullopt;
    }
    const auto runtime_status_path =
        desired_state_path_support_.RuntimeStatusPathForNode(*local_state, node_name);
    if (!runtime_status_path.has_value()) {
      return std::nullopt;
    }
    const auto* infer = ModelInstanceForNode(*local_state, node_name);
    const auto status = infer == nullptr ? naim::LoadRuntimeStatusJson(*runtime_status_path) :
        HostdModelStatusAdmission{}.Load(*runtime_status_path);
    if (status.has_value() && infer != nullptr) {
      return HostdModelStatusAdmission{}.Admit(*status, *local_state, *infer);
    }
    return status;
  }

  for (const auto& local_state :
       local_state_repository_.LoadAllLocalAppliedStates(state_root, node_name)) {
    const auto runtime_status_path =
        desired_state_path_support_.RuntimeStatusPathForNode(local_state, node_name);
    if (!runtime_status_path.has_value()) {
      continue;
    }
    const auto* infer = ModelInstanceForNode(local_state, node_name);
    const auto runtime_status = infer == nullptr ? naim::LoadRuntimeStatusJson(*runtime_status_path) :
        HostdModelStatusAdmission{}.Load(*runtime_status_path);
    if (runtime_status.has_value()) {
      return infer == nullptr ? runtime_status :
          std::optional<naim::RuntimeStatus>(HostdModelStatusAdmission{}.Admit(*runtime_status, local_state, *infer));
    }
  }
  return std::nullopt;
}

void HostdLocalRuntimeStateSupport::WaitForLocalRuntimeStatus(
    const std::string& state_root,
    const std::string& node_name,
    const std::optional<std::string>& plane_name,
    std::chrono::seconds timeout) const {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  const std::string wait_started_at = UtcNowIso();
  while (std::chrono::steady_clock::now() < deadline) {
    // A replica that cannot start keeps the plane gateway not ready.
    ThrowOnGpuMemoryFailure(
        runtime_telemetry_support_.LoadLocalInstanceRuntimeStatuses(
            state_root, node_name, plane_name),
        wait_started_at);
    if (const auto runtime_status = LoadLocalRuntimeStatus(state_root, node_name, plane_name);
        runtime_status.has_value() && runtime_status->ready && runtime_status->launch_ready &&
        runtime_status->inference_ready &&
        (runtime_status->gateway_health_url.empty() || runtime_status->gateway_ready)) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  throw std::runtime_error(
      "timed out waiting for plane runtime readiness on node '" + node_name + "'");
}

std::size_t HostdLocalRuntimeStateSupport::ExpectedRuntimeStatusCountForNode(
    const naim::DesiredState& desired_node_state,
    const std::string& node_name) const {
  std::size_t count = 0;
  for (const auto& instance : desired_node_state.instances) {
    if (instance.node_name == node_name && InstanceProducesRuntimeStatus(instance)) {
      ++count;
    }
  }
  return count;
}

void HostdLocalRuntimeStateSupport::WaitForLocalInstanceRuntimeStatuses(
    const std::string& state_root,
    const std::string& node_name,
    const std::optional<std::string>& plane_name,
    std::size_t expected_count,
    std::chrono::seconds timeout) const {
  if (expected_count == 0) {
    return;
  }
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  const std::string wait_started_at = UtcNowIso();
  while (std::chrono::steady_clock::now() < deadline) {
    const auto statuses = runtime_telemetry_support_.LoadLocalInstanceRuntimeStatuses(
        state_root,
        node_name,
        plane_name);
    std::size_t ready_count = 0;
    for (const auto& status : statuses) {
      if (status.ready &&
          (status.runtime_phase == "running" || status.runtime_phase == "ready")) {
        ++ready_count;
      }
    }
    ThrowOnGpuMemoryFailure(statuses, wait_started_at);
    if (ready_count >= expected_count) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  throw std::runtime_error(
      "timed out waiting for instance runtime readiness on node '" + node_name + "'");
}

bool HostdLocalRuntimeStateSupport::InstanceProducesRuntimeStatus(
    const naim::InstanceSpec& instance) {
  return instance.role == naim::InstanceRole::Infer ||
         instance.role == naim::InstanceRole::Worker ||
         instance.role == naim::InstanceRole::Skills ||
         instance.role == naim::InstanceRole::Interaction;
}

}  // namespace naim::hostd
