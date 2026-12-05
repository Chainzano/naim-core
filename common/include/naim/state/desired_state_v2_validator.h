#pragma once

#include <optional>

#include <nlohmann/json.hpp>

namespace naim {

class DesiredStateV2Validator final {
 public:
  static void ValidateOrThrow(const nlohmann::json& value);

 private:
  explicit DesiredStateV2Validator(const nlohmann::json& value);

  void Validate();
  void ValidateTopLevel() const;
  void ValidateModel() const;
  void ValidateFeatures() const;
  void ValidateRuntime() const;
  void ValidatePlacement() const;
  void ValidateTopology() const;
  void ValidateLegacyPlacementCompatibility() const;
  void ValidateInfer() const;
  void ValidateReplicaWorkerNodes(int workers_per_replica) const;
  void ValidateWorker() const;
  void ValidateWorkerGpuDevices(const nlohmann::json& worker) const;
  void ValidateWorkerResources() const;
  void ValidateVoiceModuleResources() const;
  void ValidateApp() const;
  void ValidateSingleAppSpec(
      const nlohmann::json& app,
      const char* field_name,
      bool require_name) const;
  void ValidateSkills() const;
  void ValidateInteraction() const;
  void ValidateOffice() const;
  void ValidateBrowsing() const;
  void ValidateHooks() const;
  void ValidateModelMembers() const;

  void RequireObject(const char* field_name) const;
  void ValidateStartBlock(const nlohmann::json& service_json, const char* service_name) const;
  bool LegacyTopologyPlacementEnabled() const;
  std::optional<std::string> KnownNodeExecutionMode(const std::string& node_name) const;
  void ValidateNodeRoleCompatibility(
      const std::string& node_name,
      const char* service_name,
      const char* required_role) const;

  const nlohmann::json& value_;
};

}  // namespace naim
