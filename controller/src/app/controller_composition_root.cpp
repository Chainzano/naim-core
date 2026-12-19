#include "naim/controller/app/controller_composition_root.h"

#include <utility>

#include "naim/api/server/control_node.h"
#include "naim/api/server/controller_component_factory.h"
#include "naim/core/stop_signal.h"

namespace naim::controller {

ControllerCompositionRoot::ControllerCompositionRoot(
    std::string db_path,
    std::string artifacts_root,
    ControlNodeSettings settings)
    : settings_(std::move(settings)),
      factory_(std::make_unique<ControllerComponentFactory>(settings_)),
      db_path_(std::move(db_path)),
      artifacts_root_(std::move(artifacts_root)),
      bundle_cli_service_(factory_->CreateBundleCliService()),
      read_model_cli_service_(factory_->CreateReadModelCliService()),
      host_registry_service_(factory_->CreateHostRegistryService(db_path_)),
      plane_service_(factory_->CreatePlaneService(db_path_)),
      assignment_orchestration_service_(factory_->CreateAssignmentOrchestrationService()),
      scheduler_service_(factory_->CreateSchedulerService(db_path_, artifacts_root_)) {}

ControllerCompositionRoot::~ControllerCompositionRoot() = default;

int ControllerCompositionRoot::Serve(
    const std::string &listen_host, int listen_port,
    const std::optional<std::string> &skills_factory_upstream,
    const std::optional<std::string> &internal_listen_host) {
  ControlNodeOptions options{
      .db_path = db_path_,
      .artifacts_root = artifacts_root_,
      .listen_host = listen_host,
      .listen_port = listen_port,
      .internal_listen_host = internal_listen_host,
      .skills_factory_upstream = skills_factory_upstream,
      .settings = settings_,
  };
  // Build tree places of the llama.cpp tools.
#if defined(NAIM_LLAMA_CPP_SOURCE_TREE)
  options.settings.control.models.built_tools.source_tree = NAIM_LLAMA_CPP_SOURCE_TREE;
#endif
#if defined(NAIM_LLAMA_CPP_RUNTIME_OUTPUT_DIR)
  options.settings.control.models.built_tools.quantize_dir = NAIM_LLAMA_CPP_RUNTIME_OUTPUT_DIR;
#endif
  const StopSignal stop(ControlNode::kStopLimit);
  return ControlNode(std::move(options)).Serve(stop.Token());
}

int ControllerCompositionRoot::ServeSkillsFactory(
    const std::string& listen_host,
    int listen_port) {
  const StopSignal stop(ControlNode::kStopLimit);
  return ControlNode({.db_path = db_path_,
                      .artifacts_root = artifacts_root_,
                      .listen_host = listen_host,
                      .listen_port = listen_port,
                      .internal_listen_host = std::nullopt,
                      .skills_factory_upstream = std::nullopt,
                      .settings = settings_})
      .ServeSkillsFactory(stop.Token());
}

ControllerCli ControllerCompositionRoot::BuildCli(const ControllerCommandLine& cli) {
  return ControllerCli(
      cli,
      *host_registry_service_,
      *plane_service_,
      *scheduler_service_,
      *bundle_cli_service_,
      *read_model_cli_service_,
      *assignment_orchestration_service_,
      *this);
}

}  // namespace naim::controller
