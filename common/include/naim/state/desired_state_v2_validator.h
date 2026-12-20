#pragma once

#include <nlohmann/json.hpp>

namespace naim {

class DesiredStateV2Validator final {
 public:
  static void ValidateOrThrow(const nlohmann::json& value);
  // Refuses an empty plane_mode in a new state of a plane. A stored plane with it
  // still loads as "compute", so ValidateOrThrow does not refuse it.
  static void RequirePlaneMode(const nlohmann::json& value);

 private:
  explicit DesiredStateV2Validator(const nlohmann::json& value);

  void Validate();
  void ValidateTopLevel() const;
  void ValidateModel() const;
  void ValidateFeatures() const;
  void ValidateRuntime() const;
  void ValidateRemovedPlacementFields() const;
  void ValidatePlacement() const;
  void ValidateWorkerNodes(const nlohmann::json& worker_nodes) const;
  void ValidateServiceNodes(const nlohmann::json& placement) const;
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
  void ValidateDistrict() const;

  void RequireObject(const char* field_name) const;
  void ValidateStartBlock(const nlohmann::json& service_json, const char* service_name) const;

  const nlohmann::json& value_;
};

}  // namespace naim
