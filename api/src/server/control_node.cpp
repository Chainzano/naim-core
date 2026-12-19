#include "naim/api/server/control_node.h"

#include <utility>

#include "naim/api/server/controller_component_factory.h"
#include "naim/api/server/controller_main_includes.h"
#include "naim/api/server/controller_serve_support.h"

namespace naim::controller {

ControlNode::ControlNode(ControlNodeOptions options) : options_(std::move(options)) {}

int ControlNode::Serve(std::stop_token stop) const {
  const auto& settings = options_.settings;
  {
    ControllerStore store(options_.db_path);
    store.Initialize();
    store.SaveRetention(settings.control.retention);
  }
  const ControllerComponentFactory factory(settings);
  TelemetryLiveStore telemetry;
  AuthSupportService auth_support;
  const auto bundle_cli_service = factory.CreateBundleCliService();
  const auto assignment_orchestration_service = factory.CreateAssignmentOrchestrationService();
  ControllerConnectorService connector_service(options_.db_path, settings.sign_in, telemetry);
  CommunicationHttpService communication_service(connector_service);

  auto interaction_http_service = factory.CreateInteractionHttpService();
  auto auth_http_service = factory.CreateAuthHttpService(auth_support);
  auto hostd_http_service = factory.CreateHostdHttpService(telemetry);
  BundleHttpService bundle_http_service(*bundle_cli_service);
  auto model_library_service = factory.CreateModelLibraryService();
  model_library_service.EndInterruptedJobs(options_.db_path);
  ModelLibraryHttpService model_library_http_service{
      ModelLibraryHttpSupport(model_library_service)};
  auto training_service = factory.CreateTrainingService();
  auto knowledge_vault_http_service = factory.CreateKnowledgeVaultHttpService();
  auto plane_http_service = factory.CreatePlaneHttpService();
  plane_http_service.SetModelLibrary([&model_library_service](const std::string& db_path) {
    return model_library_service.BuildPayload(db_path).at("items");
  });
  auto skills_factory_http_service =
      factory.CreateSkillsFactoryHttpService(options_.skills_factory_upstream);
  // The model creates skills through the same SkillsFactory route and plane
  // catalog as the operator.
  interaction_http_service.SetSkillAuthoring(
      [&skills_factory_http_service](const std::string& db_path, const HttpRequest& request) {
        auto response = skills_factory_http_service.HandleRequest(db_path, "", RoutedRequest(request));
        if (!response) throw std::runtime_error("no SkillsFactory route for " + request.path);
        return *response;
      },
      [&plane_http_service, artifacts_root = options_.artifacts_root](
          const std::string& db_path, const std::string& plane_name,
          const std::string& skill_id, const std::vector<std::string>& effects) {
        plane_http_service.skill_catalog().AttachSkill(db_path, plane_name, skill_id,
                                                       artifacts_root, effects);
      });
  auto read_model_service = factory.CreateReadModelService();
  auto read_model_http_service =
      factory.CreateReadModelHttpService(read_model_service, telemetry);
  auto scheduler_http_service =
      factory.CreateSchedulerHttpService(read_model_service);

  return serve_support::ServeControllerHttp(
      options_.db_path, options_.artifacts_root, options_.listen_host, options_.listen_port,
      options_.internal_listen_host,
      &communication_service,
      auth_support, auth_http_service, interaction_http_service,
      &connector_service,
      hostd_http_service, bundle_http_service, model_library_http_service,
      training_service, knowledge_vault_http_service, plane_http_service,
      skills_factory_http_service, read_model_service, read_model_http_service,
      scheduler_http_service, *assignment_orchestration_service, settings, telemetry,
      std::move(stop));
}

int ControlNode::ServeSkillsFactory(std::stop_token stop) const {
  const ControllerComponentFactory factory(options_.settings);
  auto skills_factory = factory.CreateSkillsFactoryHttpService(std::nullopt);
  return serve_support::ServeSkillsFactoryHttp(options_.db_path, options_.artifacts_root,
                                               options_.listen_host, options_.listen_port,
                                               skills_factory, std::move(stop));
}

}  // namespace naim::controller
