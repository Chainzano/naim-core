#pragma once

#include "naim/controller/app/controller_component_factory.h"
#include "naim/controller/app/controller_main_includes.h"

namespace naim::controller {

class ControllerHttpComponentFactory final {
 public:
  InteractionHttpService CreateInteractionHttpService() const;
  AuthHttpService CreateAuthHttpService(AuthSupportService& auth_support) const;
  HostdHttpService CreateHostdHttpService() const;
  ControllerConnectorService CreateConnectorService(  const std::string &db_path) const;

  CommunicationHttpService CreateCommunicationService(ControllerConnectorService &conenctor) const;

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
