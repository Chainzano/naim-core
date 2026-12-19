#pragma once

#include <stop_token>

#include "naim/api/server/controller_main_includes.h"

namespace naim::controller::serve_support {

int ServeControllerHttp(
    const std::string &db_path, const std::string &artifacts_root,
    const std::string &listen_host, int listen_port,
    const std::optional<std::string> &internal_listen_host,
  CommunicationHttpService* communication_service,
    AuthSupportService &auth_support, AuthHttpService &auth_http_service,
    InteractionHttpService &interaction_http_service,
  ControllerConnectorService* connector_service,
    HostdHttpService &hostd_http_service,
    BundleHttpService &bundle_http_service,
    ModelLibraryHttpService &model_library_http_service,
    TrainingService &training_service,
    KnowledgeVaultHttpService &knowledge_vault_http_service,
    PlaneHttpService &plane_http_service,
    SkillsFactoryHttpService &skills_factory_http_service,
    ReadModelService &read_model_service,
    ReadModelHttpService &read_model_http_service,
    SchedulerHttpService &scheduler_http_service,
    IAssignmentOrchestrationService &assignment_orchestration_service,
    const ControlNodeSettings &settings, TelemetryLiveStore &telemetry,
    std::stop_token stop);

int ServeSkillsFactoryHttp(
    const std::string& db_path,
    const std::string& artifacts_root,
    const std::string& listen_host,
    int listen_port,
    SkillsFactoryHttpService& skills_factory_http_service,
    std::stop_token stop);

}  // namespace naim::controller::serve_support
