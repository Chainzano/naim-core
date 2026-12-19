#include "naim/controller/app/controller_cli.h"

#include <iostream>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

ControllerCli::ControllerCli(
    const ControllerCommandLine& command_line,
    IHostRegistryService& host_registry_service,
    IPlaneService& plane_service,
    ISchedulerService& scheduler_service,
    IBundleCliService& bundle_cli_service,
    IReadModelCliService& read_model_cli_service,
    IAssignmentOrchestrationService& assignment_orchestration_service,
    IControllerServeService& serve_service)
    : command_line_(command_line),
      host_registry_service_(host_registry_service),
      plane_service_(plane_service),
      scheduler_service_(scheduler_service),
      bundle_cli_service_(bundle_cli_service),
      read_model_cli_service_(read_model_cli_service),
      assignment_orchestration_service_(assignment_orchestration_service),
      serve_service_(serve_service) {}

std::optional<int> ControllerCli::TryRun() const {
  const std::string& command = command_line_.command();

  if (command == "init-db") {
    return bundle_cli_service_.InitDb(command_line_.db().value_or("var/controller.sqlite"));
  }

  if (command == "seed-demo") {
    return bundle_cli_service_.SeedDemo(command_line_.db().value_or("var/controller.sqlite"));
  }

  if (command == "show-hostd-hosts") {
    return host_registry_service_.ShowHosts(command_line_.node());
  }

  if (command == "provision-hostd") {
    const auto node_name = command_line_.node();
    if (!node_name.has_value()) {
      return MissingRequired("--node");
    }
    return host_registry_service_.ProvisionHost(*node_name);
  }

  if (command == "show-state") {
    return read_model_cli_service_.ShowState(
        command_line_.db().value_or("var/controller.sqlite"));
  }

  if (command == "list-planes") {
    return plane_service_.ListPlanes();
  }

  if (command == "show-plane") {
    const auto plane_name = command_line_.plane();
    if (!plane_name.has_value()) {
      return MissingRequired("--plane");
    }
    return plane_service_.ShowPlane(*plane_name);
  }

  if (command == "start-plane") {
    const auto plane_name = command_line_.plane();
    if (!plane_name.has_value()) {
      return MissingRequired("--plane");
    }
    return plane_service_.StartPlane(std::cout, *plane_name);
  }

  if (command == "stop-plane") {
    const auto plane_name = command_line_.plane();
    if (!plane_name.has_value()) {
      return MissingRequired("--plane");
    }
    return plane_service_.StopPlane(std::cout, *plane_name);
  }

  if (command == "delete-plane") {
    const auto plane_name = command_line_.plane();
    if (!plane_name.has_value()) {
      return MissingRequired("--plane");
    }
    return plane_service_.DeletePlane(std::cout, *plane_name);
  }

  if (command == "show-host-assignments") {
    return read_model_cli_service_.ShowHostAssignments(
        command_line_.db().value_or("var/controller.sqlite"),
        command_line_.node());
  }

  if (command == "show-host-observations") {
    return read_model_cli_service_.ShowHostObservations(
        command_line_.db().value_or("var/controller.sqlite"),
        command_line_.plane(),
        command_line_.node(),
        command_line_.stale_after().value_or(300));
  }

  if (command == "show-host-health") {
    return read_model_cli_service_.ShowHostHealth(
        command_line_.db().value_or("var/controller.sqlite"),
        command_line_.node(),
        command_line_.stale_after().value_or(300));
  }

  if (command == "show-telemetry-health") {
    return read_model_cli_service_.ShowTelemetryHealth(
        command_line_.db().value_or("var/controller.sqlite"),
        command_line_.plane());
  }

  if (command == "show-disk-state") {
    return read_model_cli_service_.ShowDiskState(
        command_line_.db().value_or("var/controller.sqlite"),
        command_line_.node(),
        command_line_.plane());
  }

  if (command == "show-rollout-actions") {
    return scheduler_service_.ShowRolloutActions(
        command_line_.node(), command_line_.plane());
  }

  if (command == "show-rebalance-plan") {
    return scheduler_service_.ShowRebalancePlan(
        command_line_.node(), command_line_.plane());
  }

  if (command == "show-events") {
    return scheduler_service_.ShowEvents(
        command_line_.plane(),
        command_line_.node(),
        command_line_.worker(),
        command_line_.category(),
        command_line_.limit().value_or(100));
  }

  if (command == "validate-bundle") {
    const auto bundle_dir = command_line_.bundle();
    if (!bundle_dir.has_value()) {
      return MissingRequired("--bundle");
    }
    return bundle_cli_service_.ValidateBundle(std::cout, *bundle_dir);
  }

  if (command == "preview-bundle") {
    const auto bundle_dir = command_line_.bundle();
    if (!bundle_dir.has_value()) {
      return MissingRequired("--bundle");
    }
    return bundle_cli_service_.PreviewBundle(std::cout, *bundle_dir, command_line_.node());
  }

  if (command == "plan-bundle") {
    const auto bundle_dir = command_line_.bundle();
    if (!bundle_dir.has_value()) {
      return MissingRequired("--bundle");
    }
    return bundle_cli_service_.PlanBundle(
        std::cout,
        command_line_.db().value_or("var/controller.sqlite"),
        *bundle_dir);
  }

  if (command == "apply-bundle") {
    const auto bundle_dir = command_line_.bundle();
    if (!bundle_dir.has_value()) {
      return MissingRequired("--bundle");
    }
    return bundle_cli_service_.ApplyBundle(
        std::cout,
        command_line_.db().value_or("var/controller.sqlite"),
        *bundle_dir,
        command_line_.artifacts_root().value_or("var/artifacts"));
  }

  if (command == "apply-state-file") {
    const auto state_path = command_line_.state_file();
    if (!state_path.has_value()) {
      return MissingRequired("--state");
    }
    return bundle_cli_service_.ApplyStateFile(
        command_line_.db().value_or("var/controller.sqlite"),
        *state_path,
        command_line_.artifacts_root().value_or("var/artifacts"),
        !command_line_.managed_rollout());
  }

  if (command == "plan-host-ops") {
    const auto bundle_dir = command_line_.bundle();
    if (!bundle_dir.has_value()) {
      return MissingRequired("--bundle");
    }
    return bundle_cli_service_.PlanHostOps(
        std::cout,
        command_line_.db().value_or("var/controller.sqlite"),
        *bundle_dir,
        command_line_.artifacts_root().value_or("var/artifacts"),
        command_line_.node());
  }

  if (command == "apply-rebalance-proposal") {
    const auto worker_name = command_line_.worker();
    if (!worker_name.has_value()) {
      return MissingRequired("--worker");
    }
    return scheduler_service_.ApplyRebalanceProposal(std::cout, *worker_name);
  }

  if (command == "reconcile-rebalance-proposals") {
    return scheduler_service_.ReconcileRebalanceProposals(std::cout);
  }

  if (command == "scheduler-tick") {
    return scheduler_service_.SchedulerTick(std::cout);
  }

  if (command == "set-rollout-action-status") {
    const auto action_id = command_line_.id();
    if (!action_id.has_value()) {
      return MissingRequired("--id");
    }
    const auto requested_status = command_line_.status();
    if (!requested_status.has_value()) {
      return MissingRequired("--status");
    }
    return scheduler_service_.SetRolloutActionStatus(
        std::cout,
        *action_id,
        *requested_status,
        command_line_.message());
  }

  if (command == "enqueue-rollout-eviction") {
    const auto action_id = command_line_.id();
    if (!action_id.has_value()) {
      return MissingRequired("--id");
    }
    return scheduler_service_.EnqueueRolloutEviction(std::cout, *action_id);
  }

  if (command == "reconcile-rollout-actions") {
    return scheduler_service_.ReconcileRolloutActions(std::cout);
  }

  if (command == "apply-ready-rollout-action") {
    const auto action_id = command_line_.id();
    if (!action_id.has_value()) {
      return MissingRequired("--id");
    }
    return scheduler_service_.ApplyReadyRolloutAction(std::cout, *action_id);
  }

  if (command == "show-node-availability") {
    return read_model_cli_service_.ShowNodeAvailability(
        command_line_.db().value_or("var/controller.sqlite"),
        command_line_.node());
  }

  if (command == "set-node-availability") {
    const auto requested_node_name = command_line_.node();
    if (!requested_node_name.has_value()) {
      return MissingRequired("--node");
    }
    const auto requested_availability = command_line_.availability();
    if (!requested_availability.has_value()) {
      return MissingRequired("--availability");
    }
    return assignment_orchestration_service_.SetNodeAvailability(
        std::cout,
        command_line_.db().value_or("var/controller.sqlite"),
        *requested_node_name,
        naim::ParseNodeAvailability(*requested_availability),
        command_line_.message());
  }

  if (command == "retry-host-assignment") {
    const auto assignment_id = command_line_.id();
    if (!assignment_id.has_value()) {
      return MissingRequired("--id");
    }
    return assignment_orchestration_service_.RetryHostAssignment(
        std::cout,
        command_line_.db().value_or("var/controller.sqlite"),
        *assignment_id);
  }

  if (command == "rollout-release") {
    const auto manifest_path = command_line_.manifest();
    if (!manifest_path.has_value()) {
      return MissingRequired("--manifest");
    }
    return host_registry_service_.StartManagedReleaseRollout(
        *manifest_path,
        command_line_.message());
  }

  if (command == "import-bundle") {
    const auto bundle_dir = command_line_.bundle();
    if (!bundle_dir.has_value()) {
      return MissingRequired("--bundle");
    }
    return bundle_cli_service_.ImportBundle(
        std::cout,
        command_line_.db().value_or("var/controller.sqlite"),
        *bundle_dir);
  }

  if (command == "render-compose") {
    return bundle_cli_service_.RenderCompose(
        command_line_.db().value_or("var/controller.sqlite"),
        command_line_.node());
  }

  if (command == "render-infer-runtime") {
    return bundle_cli_service_.RenderInferRuntime(
        command_line_.db().value_or("var/controller.sqlite"));
  }

  if (command == "serve") {
    return serve_service_.Serve(
        command_line_.listen_host().value_or("127.0.0.1"),
        command_line_.listen_port().value_or(18080),
        command_line_.skills_factory_upstream(),
        command_line_.internal_listen_host());
  }

  if (command == "serve-skills-factory") {
    return serve_service_.ServeSkillsFactory(
        command_line_.listen_host().value_or("127.0.0.1"),
        command_line_.listen_port().value_or(18082));
  }

  if (command == "revoke-hostd") {
    const auto node_name = command_line_.node();
    if (!node_name.has_value()) {
      return MissingRequired("--node");
    }
    return host_registry_service_.RevokeHost(std::cout, *node_name, command_line_.message());
  }

  if (command == "rotate-hostd-key") {
    const auto node_name = command_line_.node();
    if (!node_name.has_value()) {
      return MissingRequired("--node");
    }
    const auto public_key = command_line_.public_key_base64();
    if (!public_key.has_value()) {
      return MissingRequired("--public-key");
    }
    return host_registry_service_.RotateHostKey(
        std::cout,
        *node_name,
        *public_key,
        command_line_.message());
  }

  if (command == "reset-hostd-onboarding") {
    const auto node_name = command_line_.node();
    if (!node_name.has_value()) {
      return MissingRequired("--node");
    }
    return host_registry_service_.ResetHostOnboarding(
        *node_name,
        command_line_.message());
  }

  if (command == "set-hostd-storage-role") {
    const auto node_name = command_line_.node();
    if (!node_name.has_value()) {
      return MissingRequired("--node");
    }
    const auto status = command_line_.status();
    if (!status.has_value()) {
      return MissingRequired("--status");
    }
    if (*status != "enabled" && *status != "disabled") {
      std::cerr << "error: --status must be enabled or disabled\n";
      return 1;
    }
    return host_registry_service_.SetHostStorageRole(
        *node_name,
        *status == "enabled",
        command_line_.message());
  }

  return std::nullopt;
}

int ControllerCli::MissingRequired(const char* option_name) const {
  std::cerr << "error: " << option_name << " is required\n";
  return 1;
}

}  // namespace naim::controller
