#pragma once

#include <nlohmann/json.hpp>

#include "naim/state/models.h"

namespace naim {

struct AppGpuPlacementDevice {
  std::string node_name;
  std::string gpu_device;
  std::string backend;
  int total_memory_mb = 0;
  int free_memory_mb = -1;
  double allocated_fraction = 0.0;
  int allocated_memory_mb = 0;
  int utilization_pct = 0;
};

class DesiredStateV2Renderer final {
 public:
  static DesiredState Render(const nlohmann::json& value);
  static void ResolveAppGpuPlacements(
      DesiredState* state, const std::vector<AppGpuPlacementDevice>& inventory);
  static void ApplyAppGpuPlacement(
      DesiredState* state, InstanceSpec* instance, const std::string& node_name,
      const std::string& gpu_device, double gpu_fraction);

 private:
  explicit DesiredStateV2Renderer(const nlohmann::json& value);

  DesiredState RenderState();

  void RenderIdentity();
  void RenderPlacement();
  void RenderFeatures();
  void RenderHooks();
  void RenderModel();
  void RenderInteraction();
  void RenderRuntime();
  void RenderNodes();
  void RenderWorkerGroup();
  void RenderSharedDisk();
  void RenderInferInstance();
  void RenderWorkerInstances();
  void RenderAppInstance();
  void RenderSkillsInstance();
  void RenderSkillRunnerInstance();
  void RenderWebGatewayInstance();
  void RenderInteractionInstance();
  void RenderOfficeInstance();
  void RenderVoiceModuleInstance();
  void RenderVoiceMakerInstance();
  void NormalizeVllmParallelismWithTopology();
  void NormalizeGpuResourceSharing();

  bool InferEnabled() const;
  int InferReplicaCount() const;
  int WorkerCount() const;
  int ExpectedWorkers() const;
  bool HasExternalAppHost() const;
  std::string ExternalAppHostAuthMode() const;
  std::string ResolveInferNodeName() const;
  std::string ResolveInferNodeName(int infer_index) const;
  std::string ResolveAppNodeName() const;
  std::string ResolveServiceNodeName(const std::string& service,
                                     const std::string& default_node) const;
  const nlohmann::json& ServiceNodesJson() const;
  std::string ResolveWorkerNodeName(int worker_index) const;
  const nlohmann::json& WorkerNodesJson() const;
  std::optional<std::string> ResolveWorkerGpuDevice(int worker_index) const;
  const nlohmann::json& VoiceModuleResources() const;
  bool VoiceModuleGpuEnabled() const;
  const nlohmann::json& VoiceMakerResources() const;
  bool VoiceMakerGpuEnabled() const;
  std::string DefaultNodeName() const;
  std::string SharedDiskNodeName() const;

  std::string StripBundleRefPrefix(const std::string& value) const;
  std::string BuildWorkerName(int index, int total_workers) const;
  std::string BuildPlaneSharedDiskName() const;
  std::string BuildInferInstanceName(int infer_index = 0) const;
  std::string BuildAppInstanceName() const;
  std::string BuildAppInstanceName(const std::string& app_name, bool primary) const;
  std::string BuildSkillsInstanceName() const;
  std::string BuildSkillRunnerInstanceName() const;
  std::string BuildWebGatewayInstanceName() const;
  std::string BuildInteractionInstanceName() const;
  std::string BuildOfficeInstanceName() const;
  std::string BuildVoiceModuleInstanceName() const;
  std::string BuildVoiceMakerInstanceName() const;
  int BuildInferApiPort(int infer_index) const;
  int BuildInferGatewayPort(int infer_index) const;
  int BuildInferLlamaPort(int infer_index) const;
  int BuildSkillsHostPort() const;
  int BuildSkillRunnerHostPort() const;
  int BuildWebGatewayHostPort() const;
  int BuildInteractionHostPort() const;
  int BuildOfficeHostPort() const;
  int BuildVoiceModuleHostPort() const;
  int BuildVoiceMakerHostPort() const;
  std::string BuildReplicaUpstreams(const std::vector<InstanceSpec>& infer_instances) const;
  std::string InferInstanceNameForWorker(int worker_index) const;
  std::vector<std::pair<std::string, std::string>> ResolveWorkerGpuSlots() const;
  std::string BuildPlaneSharedHostPath() const;
  std::string BuildInstancePrivateHostPath(const std::string& instance_name) const;
  std::string BuildAppModelHostPath(
      const std::string& instance_name,
      const std::string& model_name,
      const std::string& mount_path,
      const std::string& source_path) const;
  std::string BuildAppCommandFromScriptRef(const std::string& script_ref) const;
  std::string BuildCommandFromStartSpec(
      const nlohmann::json& start,
      const std::string& default_command) const;
  void ApplyExternalAppHostMetadata(
      InstanceSpec* instance,
      const std::string& binding) const;
  std::string DefaultInferRuntimeBackend() const;
  std::string DefaultWorkerBootMode() const;
  static std::string NormalizeAppNameToken(const std::string& value);
  void NormalizeInferenceSettings();

  int ExtractPrivateDiskSizeGb(const nlohmann::json& service_json, int default_size_gb) const;
  std::string ExtractPrivateMountPath(
      const nlohmann::json& service_json,
      const std::string& default_mount_path) const;

  InteractionSettings::CompletionPolicy DefaultCompletionPolicy() const;
  InteractionSettings::CompletionPolicy DefaultLongCompletionPolicy() const;

  const nlohmann::json& value_;
  DesiredState state_;
  nlohmann::json infer_json_;
  nlohmann::json worker_json_;
  nlohmann::json resources_json_;
  nlohmann::json worker_resources_json_;
  nlohmann::json voice_module_resources_json_;
  nlohmann::json voice_maker_resources_json_;
  nlohmann::json app_json_;
  std::vector<nlohmann::json> apps_json_;
  nlohmann::json skills_json_;
  nlohmann::json browsing_json_;
  nlohmann::json knowledge_json_;
  nlohmann::json features_json_;
  std::vector<std::string> infer_names_;
};

}  // namespace naim
