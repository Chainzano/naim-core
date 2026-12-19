#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/host/app/hostd_host_state_restore_phase.h"
#include "naim/host/backend/hostd_backend_factory.h"
#include "naim/state/models.h"

namespace naim::hostd {

class IHostdObservationSupport {
 public:
  virtual ~IHostdObservationSupport() = default;

  virtual void ShowLocalState(const std::string& node_name, const std::string& state_root) const = 0;
  virtual void ShowRuntimeStatus(const std::string& node_name, const std::string& state_root) const = 0;
  virtual naim::HostObservation BuildObservedStateSnapshot(
      const std::string& node_name,
      const std::string& storage_root,
      const std::string& state_root,
      naim::HostObservationStatus status,
      const std::string& status_message,
      const std::optional<int>& assignment_id = std::nullopt) const = 0;
  virtual naim::HostTelemetryFrame BuildTelemetryFrame(
      const std::string& node_name,
      const std::string& storage_root,
      const std::string& state_root,
      int interval_ms,
      int ttl_ms,
      bool include_slow_lane) const = 0;
  virtual void AppendHostdEvent(
      HostdBackend& backend,
      const std::string& category,
      const std::string& event_type,
      const std::string& message,
      const nlohmann::json& payload,
      const std::string& plane_name,
      const std::string& node_name,
      const std::string& worker_name,
      const std::optional<int>& assignment_id,
      const std::optional<int>& rollout_action_id,
      const std::string& severity) const = 0;
  // Delegates the cgroups of restarted skill-runner containers again. Returns
  // the failures for the observed state.
  virtual std::vector<std::string> SuperviseSkillRunnerCgroups(
      const std::string& node_name, const std::string& state_root) const {
    (void)node_name;
    (void)state_root;
    return {};
  }
  // Mounts the managed disks and installs the network guards of the applied
  // state again (see HostdHostStateRestoreSupport). Returns the report.
  virtual nlohmann::json RestoreHostState(
      const std::string& node_name,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root,
      HostStateRestorePhase phase,
      HostdBackend* backend) const {
    (void)node_name;
    (void)storage_root;
    (void)runtime_root;
    (void)state_root;
    (void)phase;
    (void)backend;
    return nlohmann::json::object();
  }
};

class HostdObservationService {
 public:
  HostdObservationService(
      const IHostdBackendFactory& backend_factory,
      const IHostdObservationSupport& support);

  void ShowLocalState(const std::string& node_name, const std::string& state_root) const;
  void ShowRuntimeStatus(const std::string& node_name, const std::string& state_root) const;
  void ReportObservedState(
      HostdBackend& backend,
      const naim::HostObservation& observation,
      const std::string& source_label) const;
  void ReportLocalObservedState(
      const std::optional<std::string>& db_path,
      const std::optional<std::string>& controller_url,
      const std::optional<std::string>& host_private_key_path,
      const std::optional<std::string>& controller_fingerprint,
      const std::optional<std::string>& onboarding_key,
      const std::optional<std::string>& onboarding_key_file,
      const std::string& node_name,
      const std::string& storage_root,
      const std::string& state_root,
      const std::optional<std::vector<std::string>>& roles = std::nullopt) const;
  void ReportLocalTelemetry(
      const std::optional<std::string>& db_path,
      const std::optional<std::string>& controller_url,
      const std::optional<std::string>& host_private_key_path,
      const std::optional<std::string>& controller_fingerprint,
      const std::optional<std::string>& onboarding_key,
      const std::optional<std::string>& onboarding_key_file,
      const std::string& node_name,
      const std::string& storage_root,
      const std::string& state_root,
      int interval_ms,
      int ttl_ms) const;
  // Writes the report of RestoreHostState. Throws when one or more parts of the
  // host state could not be restored.
  void RestoreLocalHostState(
      const std::optional<std::string>& db_path,
      const std::optional<std::string>& controller_url,
      const std::optional<std::string>& host_private_key_path,
      const std::optional<std::string>& controller_fingerprint,
      const std::optional<std::string>& onboarding_key,
      const std::optional<std::string>& onboarding_key_file,
      const std::string& node_name,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root,
      HostStateRestorePhase phase) const;
  // Returns the report. Its "failures" are the parts that could not be
  // restored. The storage phase runs before the controller: it makes no backend.
  nlohmann::json RestoreHostState(
      const std::optional<std::string>& db_path,
      const std::optional<std::string>& controller_url,
      const std::optional<std::string>& host_private_key_path,
      const std::optional<std::string>& controller_fingerprint,
      const std::optional<std::string>& onboarding_key,
      const std::optional<std::string>& onboarding_key_file,
      const std::string& node_name,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root,
      HostStateRestorePhase phase) const;
  void WatchLocalTelemetry(
      const std::optional<std::string>& db_path,
      const std::optional<std::string>& controller_url,
      const std::optional<std::string>& host_private_key_path,
      const std::optional<std::string>& controller_fingerprint,
      const std::optional<std::string>& onboarding_key,
      const std::optional<std::string>& onboarding_key_file,
      const std::string& node_name,
      const std::string& storage_root,
      const std::string& state_root,
      int interval_ms,
      int ttl_ms) const;

 private:
  const IHostdBackendFactory& backend_factory_;
  const IHostdObservationSupport& support_;
};

}  // namespace naim::hostd
