#include "naim/api/server/controller_component_factory.h"

#include "naim/control/infra/controller_composition_support.h"

namespace naim::controller {

ControllerComponentFactory::ControllerComponentFactory(const ControlNodeSettings& settings)
    : settings_(settings),
      core_(settings.control),
      planes_(core_),
      schedulers_(core_),
      interaction_runtime_{} {}

std::unique_ptr<BundleCliService> ControllerComponentFactory::CreateBundleCliService() const {
  return std::make_unique<BundleCliService>(core_.bundles);
}

std::unique_ptr<IReadModelCliService> ControllerComponentFactory::CreateReadModelCliService()
    const {
  return std::make_unique<ReadModelCliService>(
      core_.print, core_.aggregates, core_.scheduler_view, core_.settings.telemetry,
      core_.defaults.DefaultStaleAfterSeconds(),
      core_.defaults.VerificationStableSamplesRequired());
}

std::unique_ptr<IHostRegistryService> ControllerComponentFactory::CreateHostRegistryService(
    const std::string& db_path) const {
  return std::make_unique<HostRegistryService>(db_path, HostRegistryEvents());
}

std::unique_ptr<IPlaneService> ControllerComponentFactory::CreatePlaneService(
    const std::string& db_path) const {
  return std::make_unique<PlaneService>(core_.MakePlaneService(db_path));
}

std::unique_ptr<IAssignmentOrchestrationService>
ControllerComponentFactory::CreateAssignmentOrchestrationService() const {
  return std::make_unique<AssignmentOrchestrationService>(core_.assignments);
}

std::unique_ptr<ISchedulerService> ControllerComponentFactory::CreateSchedulerService(
    const std::string& db_path, const std::string& artifacts_root) const {
  return std::make_unique<SchedulerService>(
      schedulers_.CreateSchedulerService(db_path, artifacts_root));
}

InteractionHttpService ControllerComponentFactory::CreateInteractionHttpService() const {
  return InteractionHttpService(InteractionHttpSupport(
      core_.runtime_support, core_.desired_state_policy, interaction_runtime_, core_.settings));
}

AuthHttpService ControllerComponentFactory::CreateAuthHttpService(
    AuthSupportService& auth_support) const {
  return AuthHttpService(AuthHttpSupport(auth_support, settings_));
}

HostdHttpService ControllerComponentFactory::CreateHostdHttpService(
    TelemetryLiveStore& telemetry) const {
  return HostdHttpService(HostdHttpSupport(HostRegistryEvents(), core_.settings, telemetry));
}

ModelLibraryService ControllerComponentFactory::CreateModelLibraryService() const {
  return ModelLibraryService(ModelLibrarySupport(core_.request_support), core_.settings.models,
                             core_.settings.hugging_face);
}

TrainingService ControllerComponentFactory::CreateTrainingService() const {
  return TrainingService(core_.request_support, core_.settings.training);
}

KnowledgeVaultHttpService ControllerComponentFactory::CreateKnowledgeVaultHttpService() const {
  return KnowledgeVaultHttpService(core_.settings);
}

PlaneHttpService ControllerComponentFactory::CreatePlaneHttpService() const {
  return PlaneHttpService(
      PlaneHttpSupport(
          core_.request_support, planes_.mutation, planes_.registry, planes_.state,
          planes_.dashboard, core_.settings, core_.defaults.DefaultStaleAfterSeconds(),
          [this](const std::string& db_path, const RoutedRequest& request,
                 const std::string& plane_name) -> std::optional<HttpResponse> {
            ControllerStore store(db_path);
            store.Initialize();
            const auto desired_state = store.LoadDesiredState(plane_name);
            if (!desired_state.has_value()) {
              return std::nullopt;
            }
            return planes_.knowledge_vault.HandlePlaneRequest(db_path, request, *desired_state,
                                                              plane_name);
          }),
      planes_.skill_catalog);
}

SkillsFactoryHttpService ControllerComponentFactory::CreateSkillsFactoryHttpService(
    const std::optional<std::string>& upstream_target) const {
  return SkillsFactoryHttpService(core_.request_support, planes_.skills_factory, upstream_target);
}

ReadModelService ControllerComponentFactory::CreateReadModelService() const {
  return core_.read_model;
}

ReadModelHttpService ControllerComponentFactory::CreateReadModelHttpService(
    const ReadModelService& read_model_service, const TelemetryLiveStore& telemetry) const {
  return ReadModelHttpService(ReadModelHttpSupport(
      read_model_service, core_.scheduler_view, core_.aggregates,
      core_.defaults.DefaultStaleAfterSeconds(), telemetry));
}

SchedulerHttpService ControllerComponentFactory::CreateSchedulerHttpService(
    const ReadModelService& read_model_service) const {
  return SchedulerHttpService(core_.request_support, read_model_service, core_.assignments,
                              schedulers_);
}

HostRegistryEventSink ControllerComponentFactory::HostRegistryEvents() {
  return [](ControllerStore& store, const std::string& event_type, const std::string& message,
            const nlohmann::json& payload, const std::string& node_name,
            const std::string& severity) {
    composition_support::AppendControllerEvent(store, "host-registry", event_type, message,
                                               payload, "", node_name, "", std::nullopt,
                                               std::nullopt, severity);
  };
}

}  // namespace naim::controller
