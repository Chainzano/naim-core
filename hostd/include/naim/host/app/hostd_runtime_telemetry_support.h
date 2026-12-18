#pragma once

#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/state_apply/hostd_service_process_snapshot.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/models.h"

namespace naim::hostd {

class HostdRuntimeTelemetrySupport final {
 public:
  std::vector<naim::RuntimeProcessStatus> LoadLocalInstanceRuntimeStatuses(
      const std::string& state_root,
      const std::string& node_name,
      const std::optional<std::string>& plane_name = std::nullopt) const;

  std::vector<std::string> ParseTaggedCsv(
      const std::string& tagged_message,
      const std::string& tag) const;

  HostdServiceProcessSnapshot CaptureServiceHostPids(
      const std::vector<std::string>& service_names,
      const std::string& state_root, const std::string& node_name,
      const std::string& plane_name) const;

  bool VerifyEvictionAssignment(
      const naim::DesiredState& desired_state,
      const std::string& node_name,
      const std::string& state_root,
      const std::string& tagged_message,
      const HostdServiceProcessSnapshot& expected_victim_host_pids) const;

  void ResolveInstanceHostPids(std::vector<naim::RuntimeProcessStatus>* statuses) const;

 private:
  std::optional<std::string> WorkerRuntimeStatusPathForInstance(
      const naim::DesiredState& state,
      const naim::InstanceSpec& instance) const;
  naim::RuntimeProcessStatus ToProcessStatus(
      naim::RuntimeStatus status,
      const naim::InstanceSpec& instance) const;
  std::optional<naim::RuntimeProcessStatus> BuildContainerRuntimeStatusForInstance(
      const naim::InstanceSpec& instance) const;
  std::optional<std::string> ParseTaggedValue(
      const std::string& text,
      const std::string& key) const;
  std::vector<std::string> SplitCsvRow(const std::string& line) const;
  std::optional<std::string> ResolveComposeContainerIdForService(
      const std::string& service_name, const std::string& plane_name,
      const std::string& node_name) const;
  std::optional<std::string> ResolveManagedModelContainerId(
      const std::string& service_name, const std::string& plane_name,
      const std::string& node_name) const;
  std::optional<int> ResolveContainerHostPid(const std::string& container_id) const;
  std::optional<int> ResolveServiceHostPid(
      const std::string& service_name, const std::string& plane_name,
      const std::string& node_name, bool managed_voice = false) const;
  std::optional<int> ResolveServiceHostPidCached(
      const std::string& service_name, const std::string& plane_name,
      const std::string& node_name, bool managed_voice = false) const;
  bool IsContainerAbsentForService(
      const std::string& service_name, const std::string& plane_name,
      const std::string& node_name, bool check_model) const;

  struct CachedHostPid {
    std::optional<int> pid;
    std::chrono::steady_clock::time_point expires_at;
  };

  HostdCommandSupport command_support_;
  HostdDesiredStatePathSupport path_support_;
  mutable std::mutex host_pid_cache_mutex_;
  mutable std::map<std::string, CachedHostPid> host_pid_cache_;
};

}  // namespace naim::hostd
