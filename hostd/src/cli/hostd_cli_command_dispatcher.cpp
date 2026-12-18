#include "naim/host/cli/hostd_cli_command_dispatcher.h"

#include <iostream>
#include <stdexcept>

#include "naim/host/app/hostd_host_state_restore_support.h"
#include "naim/host/observation/hostd_observation_service.h"
#include "naim/host/state_apply/hostd_assignment_service.h"

namespace naim::hostd {

HostdCliCommandDispatcher::HostdCliCommandDispatcher(
    const HostdAssignmentService& assignment_service,
    const HostdObservationService& observation_service)
    : assignment_service_(assignment_service),
      observation_service_(observation_service) {}

bool HostdCliCommandDispatcher::Dispatch(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  return DispatchShowDemoOps(command_line, node_config, node_name) ||
         DispatchShowStateOps(command_line, node_config, node_name) ||
         DispatchRenderStateCompose(command_line, node_config, node_name) ||
         DispatchShowLocalState(command_line, node_name) ||
         DispatchShowRuntimeStatus(command_line, node_name) ||
         DispatchReportObservedState(command_line, node_config, node_name) ||
         DispatchRestoreHostState(command_line, node_config, node_name) ||
         DispatchReportTelemetry(command_line, node_config, node_name) ||
         DispatchTrimManagedDisks(command_line, node_config, node_name) ||
         DispatchApplyStateOps(command_line, node_config, node_name) ||
         DispatchAdoptStateOps(command_line, node_config, node_name) ||
         DispatchApplyNextAssignment(command_line, node_config, node_name);
}

bool HostdCliCommandDispatcher::DispatchRenderStateCompose(
    const HostdCommandLine &command_line, const NaimNodeConfig &node_config,
    const std::string &node_name) const {
  if (command_line.command() != "render-state-compose")
    return false;
  const auto request = resolution_support_.ResolveStateOpsRequest(
      command_line, node_config, node_name);
  std::cout << assignment_service_.RenderStateCompose(
      request.db_path, request.common.node_name, request.common.storage_root,
      request.common.runtime_root);
  return true;
}

bool HostdCliCommandDispatcher::DispatchTrimManagedDisks(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  if (command_line.command() != "trim-managed-disks") {
    return false;
  }
  const auto request =
      resolution_support_.ResolveCommonRequest(command_line, node_config, node_name);
  const auto result = assignment_service_.TrimManagedDisks(request.runtime_root);
  std::cout << result.dump() << "\n";
  if (result.value("failed", 0U) > 0U) {
    throw std::runtime_error("one or more managed disks could not be trimmed");
  }
  return true;
}

bool HostdCliCommandDispatcher::DispatchShowDemoOps(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  if (command_line.command() != "show-demo-ops") {
    return false;
  }
  const auto request =
      resolution_support_.ResolveCommonRequest(command_line, node_config, node_name);
  assignment_service_.ShowDemoOps(
      request.node_name,
      request.storage_root,
      request.runtime_root);
  return true;
}

bool HostdCliCommandDispatcher::DispatchShowStateOps(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  if (command_line.command() != "show-state-ops") {
    return false;
  }
  const auto request =
      resolution_support_.ResolveStateOpsRequest(command_line, node_config, node_name);
  assignment_service_.ShowStateOps(
      request.db_path,
      request.common.node_name,
      request.artifacts_root,
      request.common.storage_root,
      request.common.runtime_root,
      request.common.state_root);
  return true;
}

bool HostdCliCommandDispatcher::DispatchShowLocalState(
    const HostdCommandLine& command_line,
    const std::string& node_name) const {
  if (command_line.command() != "show-local-state") {
    return false;
  }
  const auto request = resolution_support_.ResolveNodeStateRequest(command_line, node_name);
  observation_service_.ShowLocalState(request.node_name, request.state_root);
  return true;
}

bool HostdCliCommandDispatcher::DispatchShowRuntimeStatus(
    const HostdCommandLine& command_line,
    const std::string& node_name) const {
  if (command_line.command() != "show-runtime-status") {
    return false;
  }
  const auto request = resolution_support_.ResolveNodeStateRequest(command_line, node_name);
  observation_service_.ShowRuntimeStatus(request.node_name, request.state_root);
  return true;
}

bool HostdCliCommandDispatcher::DispatchReportObservedState(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  if (command_line.command() != "report-observed-state") {
    return false;
  }
  const auto request =
      resolution_support_.ResolveAssignmentRequest(command_line, node_config, node_name);
  observation_service_.ReportLocalObservedState(
      request.db_path,
      request.controller_url,
      request.host_private_key_path,
      request.controller_fingerprint,
      request.onboarding_key,
      request.onboarding_key_file,
      request.common.node_name,
      request.common.storage_root,
      request.common.state_root);
  return true;
}

bool HostdCliCommandDispatcher::DispatchRestoreHostState(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  if (command_line.command() != "restore-host-state") {
    return false;
  }
  const auto phase =
      HostdHostStateRestoreSupport::ParsePhase(command_line.phase().value_or(""));
  if (!phase.has_value()) {
    throw std::runtime_error("restore-host-state needs --phase storage, start or check");
  }
  const auto request =
      resolution_support_.ResolveAssignmentRequest(command_line, node_config, node_name);
  observation_service_.RestoreLocalHostState(
      request.db_path,
      request.controller_url,
      request.host_private_key_path,
      request.controller_fingerprint,
      request.onboarding_key,
      request.onboarding_key_file,
      request.common.node_name,
      request.common.storage_root,
      request.common.runtime_root,
      request.common.state_root,
      *phase);
  return true;
}

bool HostdCliCommandDispatcher::DispatchReportTelemetry(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  if (command_line.command() != "report-telemetry") {
    return false;
  }
  const auto request =
      resolution_support_.ResolveAssignmentRequest(command_line, node_config, node_name);
  const int interval_ms = command_line.telemetry_interval_ms().value_or(2000);
  const int ttl_ms = command_line.telemetry_ttl_ms().value_or(10000);
  if (command_line.watch()) {
    observation_service_.WatchLocalTelemetry(
        request.db_path,
        request.controller_url,
        request.host_private_key_path,
        request.controller_fingerprint,
        request.onboarding_key,
        request.onboarding_key_file,
        request.common.node_name,
        request.common.storage_root,
        request.common.state_root,
        interval_ms,
        ttl_ms);
    return true;
  }
  observation_service_.ReportLocalTelemetry(
      request.db_path,
      request.controller_url,
      request.host_private_key_path,
      request.controller_fingerprint,
      request.onboarding_key,
      request.onboarding_key_file,
      request.common.node_name,
      request.common.storage_root,
      request.common.state_root,
      interval_ms,
      ttl_ms);
  return true;
}

bool HostdCliCommandDispatcher::DispatchApplyStateOps(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  if (command_line.command() != "apply-state-ops") {
    return false;
  }
  const auto request =
      resolution_support_.ResolveStateOpsRequest(command_line, node_config, node_name);
  assignment_service_.ApplyStateOps(
      request.db_path,
      request.common.node_name,
      request.artifacts_root,
      request.common.storage_root,
      request.common.runtime_root,
      request.common.state_root,
      request.compose_mode);
  return true;
}

bool HostdCliCommandDispatcher::DispatchAdoptStateOps(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  if (command_line.command() != "adopt-state-ops") {
    return false;
  }
  const auto request =
      resolution_support_.ResolveStateOpsRequest(command_line, node_config, node_name);
  assignment_service_.AdoptStateOps(
      request.db_path,
      request.common.node_name,
      request.artifacts_root,
      request.common.storage_root,
      request.common.runtime_root,
      request.common.state_root);
  return true;
}

bool HostdCliCommandDispatcher::DispatchApplyNextAssignment(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  if (command_line.command() != "apply-next-assignment") {
    return false;
  }
  const auto request =
      resolution_support_.ResolveAssignmentRequest(command_line, node_config, node_name);
  assignment_service_.ApplyNextAssignment(
      request.db_path,
      request.controller_url,
      request.host_private_key_path,
      request.controller_fingerprint,
      request.onboarding_key,
      request.onboarding_key_file,
      request.hostd_compose_file,
      request.common.node_name,
      request.common.storage_root,
      request.common.runtime_root,
      request.common.state_root,
      request.compose_mode);
  return true;
}

}  // namespace naim::hostd
