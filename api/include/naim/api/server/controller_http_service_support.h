#pragma once

#include "naim/api/server/controller_component_factory.h"
#include "naim/api/server/controller_main_includes.h"

namespace naim::controller::http_service_support {

std::string BuildInteractionUpstreamBody(
    const PlaneInteractionResolution& resolution,
    nlohmann::json payload,
    bool force_stream,
    const ResolvedInteractionPolicy& resolved_policy,
    bool structured_output_json = false);

InteractionHttpService CreateInteractionHttpService(
    const ControllerRuntimeSupportService& runtime_support_service,
    const DesiredStatePolicyService& desired_state_policy_service,
    const InteractionRuntimeSupportService& interaction_runtime_support_service);

HostdHttpService CreateHostdHttpService();

AuthHttpService CreateAuthHttpService(AuthSupportService& auth_support);
ControllerConnectorService CreateConnectorService(const std::string &db_path);
CommunicationHttpService CreateCommunicationService(ControllerConnectorService &conenctor);


ModelLibraryService CreateModelLibraryService(
    const ControllerRequestSupport& request_support,
    const LlamaCppToolPaths& conversion_tools);

ModelLibraryHttpService CreateModelLibraryHttpService(
    const ModelLibraryService& model_library_service);

}  // namespace naim::controller::http_service_support
