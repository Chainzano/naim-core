#include "app/controller_composition_root.h"

#include "app/controller_component_factory.h"
#include "app/controller_component_factory_support.h"
#include "app/controller_main_includes.h"
#include "app/controller_read_model_support.h"
#include "app/controller_serve_support.h"

namespace naim::controller {

ControllerCompositionRoot::ControllerCompositionRoot(
    std::string db_path,
    std::string artifacts_root)
    : factory_(std::make_unique<ControllerComponentFactory>()),
      db_path_(std::move(db_path)),
      artifacts_root_(std::move(artifacts_root)),
      auth_support_(std::make_unique<AuthSupportService>()),
      bundle_cli_service_(factory_->CreateBundleCliService()),
      read_model_cli_service_(factory_->CreateReadModelCliService()),
      host_registry_service_(factory_->CreateHostRegistryService(db_path_)),
      plane_service_(factory_->CreatePlaneService(db_path_)),
      assignment_orchestration_service_(factory_->CreateAssignmentOrchestrationService()),
      scheduler_service_(factory_->CreateSchedulerService(db_path_, artifacts_root_)),
      web_ui_service_(factory_->CreateWebUiService(db_path_)) {}

ControllerCompositionRoot::~ControllerCompositionRoot() = default;

int ControllerCompositionRoot::Serve(
    const std::string &listen_host, int listen_port,
    const std::optional<std::string> &requested_ui_root,
    const std::optional<std::string> &skills_factory_upstream,
    const std::optional<std::string> &internal_listen_host) {
  std::optional<std::filesystem::path> ui_root;
  if (requested_ui_root.has_value()) {
    ui_root = std::filesystem::path(*requested_ui_root);
  } else {
    ControllerUiService controller_ui_service;
    const std::filesystem::path default_ui_root = controller_ui_service.DefaultUiRoot();
    if (std::filesystem::exists(default_ui_root)) {
      ui_root = default_ui_root;
    }
  }

  auto connector_service =
    factory_->CreateConnectorService(db_path_);

  connector_service.run();

  auto communication_service =
    factory_->CreateCommunicationService(connector_service);

  auto interaction_http_service = factory_->CreateInteractionHttpService();
  auto auth_http_service = factory_->CreateAuthHttpService(*auth_support_);
  auto hostd_http_service = factory_->CreateHostdHttpService();
  auto bundle_http_service =
      read_model_support::CreateBundleHttpService(*bundle_cli_service_);
  auto model_library_service = factory_->CreateModelLibraryService();
  auto model_library_http_service =
      factory_->CreateModelLibraryHttpService(model_library_service);
  auto training_service = factory_->CreateTrainingService();
  auto knowledge_vault_http_service = KnowledgeVaultHttpService{};
  auto plane_http_service = factory_->CreatePlaneHttpService();
  auto skills_factory_http_service =
      factory_->CreateSkillsFactoryHttpService(skills_factory_upstream);
  // A program that breaks its contract is revoked like an operator revoke.
  interaction_http_service.SetPlaneSkillRevoker(
      [&skills_factory_http_service](const std::string& db_path, const std::string& skill_id,
                                     int version, const std::string& reason) {
        skills_factory_http_service.RevokeVersion(db_path, skill_id, version, reason);
      });
  // The model creates skills through the same SkillsFactory route and plane
  // catalog as the operator.
  interaction_http_service.SetSkillAuthoring(
      [&skills_factory_http_service](const std::string& db_path, const HttpRequest& request) {
        auto response = skills_factory_http_service.HandleRequest(db_path, "", request);
        if (!response) throw std::runtime_error("no SkillsFactory route for " + request.path);
        return *response;
      },
      [&plane_http_service, artifacts_root = artifacts_root_](
          const std::string& db_path, const std::string& plane_name,
          const std::string& skill_id, const std::vector<std::string>& effects) {
        plane_http_service.skill_catalog().AttachSkill(db_path, plane_name, skill_id,
                                                       artifacts_root, effects);
      });
  auto read_model_service = factory_->CreateReadModelService();
  auto read_model_http_service =
      factory_->CreateReadModelHttpService(read_model_service);
  auto scheduler_http_service =
      factory_->CreateSchedulerHttpService(read_model_service);

  return serve_support::ServeControllerHttp(
      db_path_, artifacts_root_, listen_host, listen_port, internal_listen_host,
      ui_root,
      &communication_service,
      *auth_support_, auth_http_service, interaction_http_service,
      &connector_service,
      hostd_http_service, bundle_http_service, model_library_http_service,
      training_service, knowledge_vault_http_service, plane_http_service,
      skills_factory_http_service, read_model_service, read_model_http_service,
      scheduler_http_service, *assignment_orchestration_service_);
}

int ControllerCompositionRoot::ServeSkillsFactory(
    const std::string& listen_host,
    int listen_port) {
  auto skills_factory_http_service = factory_->CreateSkillsFactoryHttpService(std::nullopt);
  return serve_support::ServeSkillsFactoryHttp(
      db_path_,
      artifacts_root_,
      listen_host,
      listen_port,
      skills_factory_http_service);
}

ControllerCli ControllerCompositionRoot::BuildCli(const ControllerCommandLine& cli) {
  return ControllerCli(
      cli,
      *host_registry_service_,
      *plane_service_,
      *scheduler_service_,
      *web_ui_service_,
      *bundle_cli_service_,
      *read_model_cli_service_,
      *assignment_orchestration_service_,
      *this);
}

}  // namespace naim::controller
