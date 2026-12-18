#include "naim/controller/app/controller_http_service_support.h"

#include "naim/api/auth/auth_http_support.h"
#include "naim/api/interaction/interaction_http_support.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/interaction/interaction_payload_builder.h"

namespace naim::controller::http_service_support {

namespace {

using SocketHandle = naim::platform::SocketHandle;

}  // namespace

std::string BuildInteractionUpstreamBody(
    const PlaneInteractionResolution& resolution,
    nlohmann::json payload,
    bool force_stream,
    const ResolvedInteractionPolicy& resolved_policy,
    bool structured_output_json) {
  return BuildInteractionUpstreamBodyPayload(
      resolution, std::move(payload), force_stream, resolved_policy, structured_output_json);
}

InteractionHttpService CreateInteractionHttpService(
    const ControllerRuntimeSupportService& runtime_support_service,
    const DesiredStatePolicyService& desired_state_policy_service,
    const InteractionRuntimeSupportService& interaction_runtime_support_service) {
  return InteractionHttpService(InteractionHttpSupport(
      runtime_support_service,
      desired_state_policy_service,
      interaction_runtime_support_service));
}

HostdHttpService CreateHostdHttpService() {
  return HostdHttpService(HostdHttpSupport(
      [](naim::ControllerStore& store,
         const std::string& event_type,
         const std::string& message,
         const nlohmann::json& payload,
         const std::string& node_name,
         const std::string& severity) {
        composition_support::AppendControllerEvent(
            store,
            "host-registry",
            event_type,
            message,
            payload,
            "",
            node_name,
            "",
            std::nullopt,
            std::nullopt,
            severity);
      }));
}

AuthHttpService CreateAuthHttpService(AuthSupportService& auth_support) {
  return AuthHttpService(AuthHttpSupport(auth_support));
}

ModelLibraryService CreateModelLibraryService(
    const ControllerRequestSupport& request_support) {
  // Build tree places of the llama.cpp tools. An installed program gives
  // them with NAIM_MODEL_LIBRARY_CONVERT_SCRIPT and NAIM_MODEL_LIBRARY_QUANTIZE_BIN.
  LlamaCppToolPaths conversion_tools;
#if defined(NAIM_LLAMA_CPP_SOURCE_TREE)
  conversion_tools.source_tree = NAIM_LLAMA_CPP_SOURCE_TREE;
#endif
#if defined(NAIM_LLAMA_CPP_RUNTIME_OUTPUT_DIR)
  conversion_tools.quantize_dir = NAIM_LLAMA_CPP_RUNTIME_OUTPUT_DIR;
#endif
  return ModelLibraryService(ModelLibrarySupport(request_support),
                             std::move(conversion_tools));
}

ModelLibraryHttpService CreateModelLibraryHttpService(
    const ModelLibraryService& model_library_service) {
  return ModelLibraryHttpService(ModelLibraryHttpSupport(model_library_service));
}

ControllerConnectorService CreateConnectorService(const std::string &db_path) {
  return ControllerConnectorService(db_path);

}

CommunicationHttpService CreateCommunicationService(ControllerConnectorService& conenctor) {
  return CommunicationHttpService(
                                  conenctor);

}

}  // namespace naim::controller::http_service_support
