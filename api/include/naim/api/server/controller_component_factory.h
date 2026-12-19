#pragma once

#include <memory>
#include <optional>
#include <string>

#include "naim/api/server/controller_core_services.h"
#include "naim/api/server/controller_main_includes.h"
#include "naim/api/server/controller_plane_services.h"
#include "naim/api/server/controller_scheduler_service_factory.h"
#include "naim/api/settings/control_node_settings.h"

namespace naim::controller {

// Makes the parts of one control node and owns the services that they share. It
// must live longer than its parts, and the settings longer than the factory.
class ControllerComponentFactory final {
 public:
  explicit ControllerComponentFactory(const ControlNodeSettings& settings);
  ControllerComponentFactory(const ControllerComponentFactory&) = delete;
  ControllerComponentFactory& operator=(const ControllerComponentFactory&) = delete;

  std::unique_ptr<BundleCliService> CreateBundleCliService() const;
  std::unique_ptr<IReadModelCliService> CreateReadModelCliService() const;
  std::unique_ptr<IHostRegistryService> CreateHostRegistryService(
      const std::string& db_path) const;
  std::unique_ptr<IPlaneService> CreatePlaneService(const std::string& db_path) const;
  std::unique_ptr<IAssignmentOrchestrationService> CreateAssignmentOrchestrationService() const;
  std::unique_ptr<ISchedulerService> CreateSchedulerService(
      const std::string& db_path, const std::string& artifacts_root) const;

  InteractionHttpService CreateInteractionHttpService() const;
  AuthHttpService CreateAuthHttpService(AuthSupportService& auth_support) const;
  HostdHttpService CreateHostdHttpService(TelemetryLiveStore& telemetry) const;
  ModelLibraryService CreateModelLibraryService() const;
  TrainingService CreateTrainingService() const;
  KnowledgeVaultHttpService CreateKnowledgeVaultHttpService() const;
  PlaneHttpService CreatePlaneHttpService() const;
  SkillsFactoryHttpService CreateSkillsFactoryHttpService(
      const std::optional<std::string>& upstream_target = std::nullopt) const;
  ReadModelService CreateReadModelService() const;
  ReadModelHttpService CreateReadModelHttpService(const ReadModelService& read_model_service,
                                                  const TelemetryLiveStore& telemetry) const;
  SchedulerHttpService CreateSchedulerHttpService(
      const ReadModelService& read_model_service) const;

 private:
  static HostRegistryEventSink HostRegistryEvents();

  const ControlNodeSettings& settings_;
  const ControllerCoreServices core_;
  const ControllerPlaneServices planes_;
  const ControllerSchedulerServiceFactory schedulers_;
  const InteractionRuntimeSupportService interaction_runtime_;
};

}  // namespace naim::controller
