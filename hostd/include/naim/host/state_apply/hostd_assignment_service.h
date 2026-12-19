#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "naim/core/runtime_http_policy.h"
#include "naim/host/backend/hostd_backend_factory.h"
#include "naim/host/cli/hostd_command_line.h"
#include "naim/host/config/node_agent_settings.h"
#include "naim/host/observation/hostd_observation_service.h"
#include "naim/host/state_apply/hostd_service_process_snapshot.h"
#include "naim/state/models.h"

namespace naim::hostd {

class IHostdAssignmentSupport {
 public:
  virtual ~IHostdAssignmentSupport() = default;

  virtual naim::DesiredState RebaseStateForRuntimeRoot(
      naim::DesiredState state,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root) const = 0;
  virtual nlohmann::json BuildAssignmentProgressPayload(
      const std::string& phase,
      const std::string& phase_label,
      const std::string& message,
      int progress_percent,
      const std::string& plane_name,
      const std::string& node_name) const = 0;
  virtual void PublishAssignmentProgress(
      HostdBackend* backend,
      const std::optional<int>& assignment_id,
      const nlohmann::json& progress) const = 0;
  virtual std::vector<std::string> ParseTaggedCsv(
      const std::string& tagged_message,
      const std::string& tag) const = 0;
  virtual naim::HostObservation BuildObservedStateSnapshot(
      const std::string& node_name,
      const std::string& storage_root,
      const std::string& state_root,
      naim::HostObservationStatus status,
      const std::string& status_message,
      const std::optional<int>& assignment_id = std::nullopt) const = 0;
  virtual HostdServiceProcessSnapshot CaptureServiceHostPids(
      const std::vector<std::string>& service_names,
      const std::string& state_root, const std::string& node_name,
      const std::string& plane_name) const = 0;
  virtual bool VerifyEvictionAssignment(
      const naim::DesiredState& desired_state,
      const std::string& node_name,
      const std::string& state_root,
      const std::string& tagged_message,
      const HostdServiceProcessSnapshot& expected_victim_host_pids) const = 0;
  virtual void ApplyDesiredNodeState(
      const naim::DesiredState& desired_node_state,
      const std::string& artifacts_root,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root,
      ComposeMode compose_mode,
      const std::string& source_label,
      const std::optional<int>& desired_generation,
      const std::optional<int>& assignment_id,
      HostdBackend* backend) const = 0;
  virtual void AdoptDesiredNodeState(
      const naim::DesiredState& desired_node_state,
      const std::string& artifacts_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root,
      const std::optional<int>& desired_generation) const = 0;
  // Returns false when the operator stopped the download.
  virtual bool DownloadModelLibraryArtifacts(
      const nlohmann::json& payload,
      const std::string& node_name,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const = 0;
  virtual void ReconcileModelTrainingJobs(const std::string &node_name,
                                          HostdBackend *backend) const = 0;
  virtual void ObserveModelTrainingJobProgress(const std::string &,
                                               HostdBackend *) const {}
  virtual void RenewModelTrainingJobLeases(const std::string&, HostdBackend*) const {}
  virtual nlohmann::json ControlModelTrainingJob(const nlohmann::json &payload) const = 0;
  virtual nlohmann::json PrepareControllerCheckInputs(
      const nlohmann::json &, const std::string &, HostdBackend *, int) const {
    throw std::runtime_error("This worker cannot copy controller check inputs.");
  }
  virtual nlohmann::json ReleaseModelTrainingFiles(
      const nlohmann::json &payload, const std::string &node_name,
      HostdBackend *backend, int assignment_id) const = 0;
  virtual void RunModelTrainingJob(
      const nlohmann::json& payload,
      const std::string& node_name,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const = 0;
  virtual void ReadModelArtifactChunk(
      const nlohmann::json& payload,
      const std::string& node_name,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const = 0;
  virtual void BuildModelArtifactManifest(
      const nlohmann::json& payload,
      const std::string& node_name,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const = 0;
  virtual void ApplyKnowledgeVaultService(
      const nlohmann::json& payload,
      const std::string& node_name,
      const std::string& storage_root,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const = 0;
  virtual void InspectKnowledgeVaultService(
      const nlohmann::json& payload,
      const std::string& node_name,
      const std::string& storage_root,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const = 0;
  virtual void StopKnowledgeVaultService(
      const nlohmann::json& payload,
      const std::string& node_name,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const = 0;
  virtual void ExecuteRuntimeHttpProxy(
      const nlohmann::json& payload,
      const std::string& node_name,
      const std::string& state_root,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const = 0;
  virtual void ExecuteHostSelfUpdate(
      const nlohmann::json& payload,
      const std::string& node_name,
      const std::optional<std::string>& host_private_key_path,
      const std::optional<std::string>& hostd_compose_file,
      const std::string& state_root,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const = 0;
  virtual void ShowDemoOps(
      const std::string& node_name,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root) const = 0;
  virtual void ShowStateOps(
      const std::string& db_path,
      const std::string& node_name,
      const std::string& artifacts_root,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root) const = 0;
  virtual nlohmann::json TrimManagedDisks(
      const std::optional<std::string>& runtime_root) const = 0;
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
};

class HostdAssignmentService {
 public:
  static std::string FailureEventCategory(
      const naim::HostAssignment &assignment) {
    return naim::core::IsRuntimeRequestAssignment(assignment.assignment_type)
               ? "runtime-request"
               : "host-assignment";
  }

  static std::string FailureEventMessage(
      const naim::HostAssignment &assignment, const std::string &error_message) {
    if (!naim::core::IsRuntimeRequestAssignment(assignment.assignment_type)) {
      return error_message;
    }
    const auto request =
        nlohmann::json::parse(assignment.desired_state_json, nullptr, false);
    if (!request.is_object()) {
      return "Runtime request on " + assignment.node_name +
             " failed: " + error_message;
    }
    const auto field = [&](const char* key, const std::string& fallback = "") {
      const auto item = request.find(key);
      return item != request.end() && item->is_string() ? item->get<std::string>() : fallback;
    };
    const auto path = field("path");
    return field("policy", "runtime") + " request " + field("method") + " " +
           path.substr(0, path.find('?')) + " on " + assignment.node_name +
           " failed: " + error_message;
  }
  // A runtime request to a service that is not applied on the node (its plane
  // stops, starts or is applied) is a warning, not an incident: the email
  // notifications send errors.
  static std::string FailureEventSeverity(
      const naim::HostAssignment &assignment, const std::string &error_message) {
    return naim::core::IsRuntimeRequestAssignment(assignment.assignment_type) &&
                   error_message.find(naim::core::kRuntimeTargetNotApplied) !=
                       std::string::npos
               ? "warning"
               : "error";
  }
  HostdAssignmentService(
      const IHostdBackendFactory& backend_factory,
      const IHostdAssignmentSupport& support,
      const HostdObservationService& observation_service,
      const NodeAgentSettings& settings);

  static bool ShouldRetryFailedAssignment(
      const naim::HostAssignment& assignment) {
    // Runtime HTTP proxy assignments are tied to a synchronous controller
    // request. Retrying them delays newer probes after a runtime recovers.
    return assignment.assignment_type != "runtime-http-proxy" &&
           assignment.attempt_count < assignment.max_attempts;
  }

  static bool ShouldReportFailedObservation(
      const naim::HostAssignment& assignment) {
    // A node-local proxy failure describes one ephemeral request, not the
    // convergence state of the host or its deployed plane.
    return assignment.assignment_type != "runtime-http-proxy";
  }

  static constexpr std::size_t RuntimeProxyDrainLimit() { return 32; }
  // Runtime proxy requests that one worker runs at the same time. Each slot
  // has its own controller session, so a slow request does not stop others.
  static constexpr std::size_t RuntimeProxyWorkerLimit() { return 8; }
  static constexpr std::size_t TrainingLaunchLimit() { return 2; }

  static bool ShouldDrainAfterAssignment(
      const naim::HostAssignment& assignment) {
    return assignment.assignment_type == "runtime-http-proxy";
  }

  // These updates can take minutes. Requests of other planes must not wait.
  static bool ServesRequestsDuringAssignment(
      const naim::HostAssignment& assignment) {
    const auto& type = assignment.assignment_type;
    return type == "apply-node-state" || type == "drain-node-state" ||
           type == "stop-plane-state" || type == "delete-plane-state" ||
           type == "evict-workers" || type == "knowledge-vault-apply" ||
           type == "knowledge-vault-stop";
  }

  void ShowDemoOps(
      const std::string& node_name,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root) const;
  void ShowStateOps(
      const std::string& db_path,
      const std::string& node_name,
      const std::string& artifacts_root,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root) const;
  std::string
  RenderStateCompose(const std::string &db_path, const std::string &node_name,
                     const std::string &storage_root,
                     const std::optional<std::string> &runtime_root) const;
  void ApplyStateOps(
      const std::string& db_path,
      const std::string& node_name,
      const std::string& artifacts_root,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root,
      ComposeMode compose_mode) const;
  void AdoptStateOps(
      const std::string& db_path,
      const std::string& node_name,
      const std::string& artifacts_root,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root) const;
  void ApplyNextAssignment(
      const std::optional<std::string>& db_path,
      const std::optional<std::string>& controller_url,
      const std::optional<std::string>& host_private_key_path,
      const std::optional<std::string>& controller_fingerprint,
      const std::optional<std::string>& onboarding_key,
      const std::optional<std::string>& onboarding_key_file,
      const std::optional<std::string>& hostd_compose_file,
      const std::string& node_name,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root,
      ComposeMode compose_mode) const;
  nlohmann::json TrimManagedDisks(
      const std::optional<std::string>& runtime_root) const;

 private:
  void ApplyClaimedAssignment(
      std::unique_ptr<HostdBackend>& backend,
      const naim::HostAssignment& assignment,
      const std::optional<std::string>& db_path,
      const std::optional<std::string>& controller_url,
      const std::optional<std::string>& host_private_key_path,
      const std::optional<std::string>& hostd_compose_file,
      const std::string& node_name,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root,
      ComposeMode compose_mode) const;

  const IHostdBackendFactory& backend_factory_;
  const IHostdAssignmentSupport& support_;
  const HostdObservationService& observation_service_;
  const NodeAgentSettings& settings_;
};

}  // namespace naim::hostd
