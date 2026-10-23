#pragma once

#include "app/controller_component_factory.h"
#include "app/controller_main_includes.h"

namespace naim::controller {

class ControllerHttpComponentFactory final {
 public:
  InteractionHttpService CreateInteractionHttpService() const;
  AuthHttpService CreateAuthHttpService(AuthSupportService& auth_support) const;
  HostdHttpService CreateHostdHttpService() const;
#ifdef NAIM_FEATURE_DELEGATION
  ControllerConnectorService CreateConnectorService(  const std::string &db_path,
                                                    const std::string &connector_host,
                                                    const std::string &node_name,
                                                    int port,
                                                    int port_proxy) const;

  CommunicationHttpService CreateCommunicationService(ControllerConnectorService &conenctor) const;
#endif  // NAIM_FEATURE_DELEGATION

  ModelLibraryService CreateModelLibraryService() const;
  ModelLibraryHttpService CreateModelLibraryHttpService(
      const ModelLibraryService& model_library_service) const;
  TrainingService CreateTrainingService() const;

 private:
  const ControllerRuntimeSupportService& RuntimeSupportService() const;
  const DesiredStatePolicyService& DesiredStatePolicyServiceInstance() const;
  const InteractionRuntimeSupportService& InteractionRuntimeSupportServiceInstance() const;
  const ControllerRequestSupport& RequestSupport() const;
};

}  // namespace naim::controller
