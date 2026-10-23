#pragma once

#include "app/controller_main_includes.h"


namespace naim::controller {

class ControllerComponentFactory final {
public:
  std::unique_ptr<BundleCliService> CreateBundleCliService() const;
  std::unique_ptr<IReadModelCliService> CreateReadModelCliService() const;
  std::unique_ptr<IHostRegistryService> CreateHostRegistryService(
    const std::string& db_path) const;
  std::unique_ptr<IPlaneService> CreatePlaneService(const std::string& db_path) const;
  std::unique_ptr<IAssignmentOrchestrationService> CreateAssignmentOrchestrationService() const;
  std::unique_ptr<ISchedulerService> CreateSchedulerService(
    const std::string& db_path,
    const std::string& artifacts_root) const;
  std::unique_ptr<IWebUiService> CreateWebUiService(const std::string& db_path) const;

  InteractionHttpService CreateInteractionHttpService() const;
  AuthHttpService CreateAuthHttpService(AuthSupportService& auth_support) const;
  HostdHttpService CreateHostdHttpService() const;
  ModelLibraryService CreateModelLibraryService() const;
  ModelLibraryHttpService CreateModelLibraryHttpService(
    const ModelLibraryService& model_library_service) const;
  TrainingService CreateTrainingService() const;
  PlaneHttpService CreatePlaneHttpService() const;
  SkillsFactoryHttpService CreateSkillsFactoryHttpService(
    const std::optional<std::string>& upstream_target = std::nullopt) const;
  ReadModelService CreateReadModelService() const;
  ReadModelHttpService CreateReadModelHttpService(
    const ReadModelService& read_model_service) const;
  SchedulerHttpService CreateSchedulerHttpService(
    const ReadModelService& read_model_service) const;
#ifdef NAIM_FEATURE_DELEGATION
  ControllerConnectorService CreateConnectorService(
    const std::string &db_path,
    const std::string &connector_host,
    const std::string &node_name,
    int port, int port_proxy) const;

  CommunicationHttpService CreateCommunicationService(
    ControllerConnectorService& conenctor) const;
#endif  // NAIM_FEATURE_DELEGATION
};

}  // namespace naim::controller
