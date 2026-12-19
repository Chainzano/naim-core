#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/host/app/hostd_app_observation_support.h"
#include "naim/host/app/hostd_bootstrap_model_support_factory.h"
#include "naim/host/app/hostd_bootstrap_transfer_support.h"
#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_compose_runtime_support.h"
#include "naim/host/app/hostd_container_name_support.h"
#include "naim/host/app/hostd_desired_state_apply_plan_support.h"
#include "naim/host/app/hostd_desired_state_apply_support.h"
#include "naim/host/app/hostd_desired_state_display_support.h"
#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/app/hostd_disk_runtime_support.h"
#include "naim/host/app/hostd_file_support.h"
#include "naim/host/app/hostd_install_layout_support.h"
#include "naim/host/app/hostd_knowledge_vault_command_support.h"
#include "naim/host/app/hostd_local_runtime_state_support.h"
#include "naim/host/app/hostd_local_state_path_support.h"
#include "naim/host/app/hostd_local_state_repository.h"
#include "naim/host/app/hostd_model_artifact_request_support.h"
#include "naim/host/app/hostd_peer_image_support.h"
#include "naim/host/app/hostd_post_deploy_support.h"
#include "naim/host/app/hostd_reporting_support.h"
#include "naim/host/app/hostd_runtime_http_proxy.h"
#include "naim/host/app/hostd_self_update_support.h"
#include "naim/host/backend/hostd_backend.h"
#include "naim/host/cli/hostd_command_line.h"
#include "naim/host/config/node_agent_settings.h"
#include "naim/host/state_apply/hostd_assignment_service.h"
#include "naim/host/state_apply/hostd_service_process_snapshot.h"
#include "naim/state/models.h"

namespace naim::hostd {

class HostdAppAssignmentSupport final : public IHostdAssignmentSupport {
 public:
  HostdAppAssignmentSupport(std::string_view program, const NodeAgentSettings& settings);

  naim::DesiredState RebaseStateForRuntimeRoot(
      naim::DesiredState state,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root) const override;
  nlohmann::json BuildAssignmentProgressPayload(
      const std::string& phase,
      const std::string& phase_label,
      const std::string& message,
      int progress_percent,
      const std::string& plane_name,
      const std::string& node_name) const override;
  void PublishAssignmentProgress(
      HostdBackend* backend,
      const std::optional<int>& assignment_id,
      const nlohmann::json& progress) const override;
  std::vector<std::string> ParseTaggedCsv(
      const std::string& tagged_message,
      const std::string& tag) const override;
  naim::HostObservation BuildObservedStateSnapshot(
      const std::string& node_name,
      const std::string& storage_root,
      const std::string& state_root,
      naim::HostObservationStatus status,
      const std::string& status_message,
      const std::optional<int>& assignment_id = std::nullopt) const override;
  HostdServiceProcessSnapshot CaptureServiceHostPids(
      const std::vector<std::string>& service_names,
      const std::string& state_root, const std::string& node_name,
      const std::string& plane_name) const override;
  bool VerifyEvictionAssignment(
      const naim::DesiredState& desired_state,
      const std::string& node_name,
      const std::string& state_root,
      const std::string& tagged_message,
      const HostdServiceProcessSnapshot& expected_victim_host_pids) const override;
  void ApplyDesiredNodeState(
      const naim::DesiredState& desired_node_state,
      const std::string& artifacts_root,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root,
      ComposeMode compose_mode,
      const std::string& source_label,
      const std::optional<int>& desired_generation,
      const std::optional<int>& assignment_id,
      HostdBackend* backend) const override;
  void AdoptDesiredNodeState(
      const naim::DesiredState& desired_node_state,
      const std::string& artifacts_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root,
      const std::optional<int>& desired_generation) const override;
  bool DownloadModelLibraryArtifacts(
      const nlohmann::json& payload,
      const std::string& node_name,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const override;
  void ReconcileModelTrainingJobs(const std::string &node_name,
                                  HostdBackend *backend) const override;
  void ObserveModelTrainingJobProgress(const std::string &node_name,
                                        HostdBackend *backend) const override;
  void RenewModelTrainingJobLeases(const std::string& node_name, HostdBackend* backend) const override;
  nlohmann::json ControlModelTrainingJob(const nlohmann::json &payload) const override;
  nlohmann::json PrepareControllerCheckInputs(
      const nlohmann::json &payload, const std::string &node_name,
      HostdBackend *backend, int assignment_id) const override;
  nlohmann::json ReleaseModelTrainingFiles(
      const nlohmann::json &payload, const std::string &node_name,
      HostdBackend *backend, int assignment_id) const override;
  void RunModelTrainingJob(
      const nlohmann::json& payload,
      const std::string& node_name,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const override;
  void ReadModelArtifactChunk(
      const nlohmann::json& payload,
      const std::string& node_name,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const override;
  void BuildModelArtifactManifest(
      const nlohmann::json& payload,
      const std::string& node_name,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const override;
  void ApplyKnowledgeVaultService(
      const nlohmann::json& payload,
      const std::string& node_name,
      const std::string& storage_root,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const override;
  void InspectKnowledgeVaultService(
      const nlohmann::json& payload,
      const std::string& node_name,
      const std::string& storage_root,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const override;
  void StopKnowledgeVaultService(
      const nlohmann::json& payload,
      const std::string& node_name,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const override;
  void ExecuteRuntimeHttpProxy(
      const nlohmann::json& payload,
      const std::string& node_name,
      const std::string& state_root,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const override;
  void ExecuteHostSelfUpdate(
      const nlohmann::json& payload,
      const std::string& node_name,
      const std::optional<std::string>& host_private_key_path,
      const std::optional<std::string>& hostd_compose_file,
      const std::string& state_root,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const override;
  void ShowDemoOps(
      const std::string& node_name,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root) const override;
  void ShowStateOps(
      const std::string& db_path,
      const std::string& node_name,
      const std::string& artifacts_root,
      const std::string& storage_root,
      const std::optional<std::string>& runtime_root,
      const std::string& state_root) const override;
  nlohmann::json TrimManagedDisks(
      const std::optional<std::string>& runtime_root) const override;
  void AppendHostdEvent(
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
      const std::string& severity) const override;

 private:
  void ReconcileModelTrainingJobsImpl(const std::string &node_name,
                                      HostdBackend *backend, bool finalize) const;
  nlohmann::json VerifyModelTrainingResult(nlohmann::json job,
                                           bool recover) const;
  void FinalizeModelTrainingJob(
      const nlohmann::json& job, const std::string& node_name, HostdBackend* backend,
      int assignment_id, nlohmann::json report, int exit_code,
      const std::string& container_name = {}) const;
  std::string program_;
  const NodeAgentSettings& settings_;
  HostdDesiredStatePathSupport path_support_;
  HostdRuntimeTelemetrySupport runtime_telemetry_support_;
  HostdLocalStatePathSupport local_state_path_support_;
  HostdLocalStateRepository local_state_repository_;
  HostdLocalRuntimeStateSupport local_runtime_state_support_;
  HostdCommandSupport command_support_;
  HostdFileSupport file_support_;
  HostdInstallLayoutSupport install_layout_support_;
  HostdPeerImageSupport peer_image_support_;
  HostdComposeRuntimeSupport compose_runtime_support_;
  HostdDiskRuntimeSupport disk_runtime_support_;
  HostdDesiredStateApplyPlanSupport apply_plan_support_;
  HostdPostDeploySupport post_deploy_support_;
  HostdReportingSupport reporting_support_;
  HostdRuntimeHttpProxy runtime_http_proxy_;
  HostdSelfUpdateSupport self_update_support_;
  HostdModelArtifactRequestSupport model_artifact_request_support_;
  HostdContainerNameSupport container_name_support_;
  HostdKnowledgeVaultCommandSupport knowledge_vault_command_support_;
  HostdBootstrapTransferSupport model_library_transfer_support_;
  HostdBootstrapModelSupportFactory bootstrap_model_support_factory_;
  HostdBootstrapModelSupport bootstrap_model_support_;
  HostdDesiredStateDisplaySupport display_support_;
  HostdDesiredStateApplySupport apply_support_;
  HostdAppObservationSupport observation_support_;
};

}  // namespace naim::hostd
