#include "naim/control/infra/controller_print_service.h"

#include <iomanip>
#include <sstream>
#include <set>
#include <stdexcept>
#include <utility>

#include "naim/state/state_json.h"

namespace naim::controller {

ControllerPrintService::ControllerPrintService() = default;

ControllerPrintService::ControllerPrintService(
    ControllerRuntimeSupportService runtime_support_service)
    : runtime_support_service_(std::move(runtime_support_service)) {}

std::optional<std::tm> ControllerPrintService::ParseDisplayTimestamp(
    const std::string& value) const {
  if (value.empty()) {
    return std::nullopt;
  }
  for (const char* format : {"%Y-%m-%d %H:%M:%S", "%Y-%m-%dT%H:%M:%S"}) {
    std::tm tm{};
    std::istringstream input(value);
    input >> std::get_time(&tm, format);
    if (!input.fail()) {
      return tm;
    }
  }
  return std::nullopt;
}

std::string ControllerPrintService::FormatDisplayTimestamp(
    const std::string& value) const {
  const auto parsed = ParseDisplayTimestamp(value);
  if (!parsed.has_value()) {
    return value.empty() ? "(empty)" : value;
  }
  std::ostringstream output;
  output << std::put_time(&*parsed, "%d/%m/%Y %H:%M:%S");
  return output.str();
}

void ControllerPrintService::PrintStateSummary(
    std::ostream& out,
    const naim::DesiredState& state) const {
  out << "plane: " << state.plane_name << "\n";
  out << "control_root: " << state.control_root << "\n";
  out << "inference:\n";
  out << "  primary_infer_node=" << state.inference.primary_infer_node
      << " net_if=" << state.inference.net_if
      << " llama_port=" << state.inference.llama_port
      << " context_window_tokens=" << state.inference.max_model_len
      << " llama_context_tokens=" << state.inference.llama_ctx_size
      << " concurrent_sequences=" << state.inference.max_num_seqs
      << " scheduler_batch_token_budget="
      << state.inference.max_num_batched_tokens
      << " gpu_memory_utilization=" << state.inference.gpu_memory_utilization
      << "\n";
  out << "gateway:\n";
  out << "  listen=" << state.gateway.listen_host << ":" << state.gateway.listen_port
      << " server_name=" << state.gateway.server_name << "\n";
  out << "nodes:\n";
  for (const auto& node : state.nodes) {
    out << "  - " << node.name << " (" << node.platform << "), gpus=";
    for (std::size_t index = 0; index < node.gpu_devices.size(); ++index) {
      if (index > 0) {
        out << ",";
      }
      const auto it = node.gpu_memory_mb.find(node.gpu_devices[index]);
      out << node.gpu_devices[index];
      if (it != node.gpu_memory_mb.end()) {
        out << "(" << it->second << "MB)";
      }
    }
    out << "\n";
  }

  out << "disks:\n";
  for (const auto& disk : state.disks) {
    out << "  - " << disk.name
        << " kind=" << naim::ToString(disk.kind)
        << " node=" << disk.node_name
        << " host_path=" << disk.host_path
        << " container_path=" << disk.container_path
        << " size_gb=" << disk.size_gb
        << "\n";
  }

  out << "instances:\n";
  for (const auto& instance : state.instances) {
    out << "  - " << instance.name
        << " role=" << naim::ToString(instance.role)
        << " node=" << instance.node_name;
    if (instance.gpu_device.has_value()) {
      out << " gpu=" << *instance.gpu_device
          << " fraction=" << instance.gpu_fraction
          << " placement_mode=" << naim::ToString(instance.placement_mode)
          << " share_mode=" << naim::ToString(instance.share_mode)
          << " priority=" << instance.priority
          << " preemptible=" << (instance.preemptible ? "true" : "false");
      if (instance.memory_cap_mb.has_value()) {
        out << " memory_cap_mb=" << *instance.memory_cap_mb;
      }
      const auto placement_it = instance.labels.find("naim.placement");
      if (placement_it != instance.labels.end()) {
        out << " placement=" << placement_it->second;
      }
      const auto action_it = instance.labels.find("naim.placement.action");
      if (action_it != instance.labels.end()) {
        out << " placement_action=" << action_it->second;
      }
      const auto score_it = instance.labels.find("naim.placement.score");
      if (score_it != instance.labels.end()) {
        out << " placement_score=" << score_it->second;
      }
      const auto decision_it = instance.labels.find("naim.placement.decision");
      if (decision_it != instance.labels.end()) {
        out << " placement_decision=" << decision_it->second;
      }
      const auto next_action_it = instance.labels.find("naim.placement.next_action");
      if (next_action_it != instance.labels.end()) {
        out << " next_action=" << next_action_it->second;
      }
      const auto next_target_it = instance.labels.find("naim.placement.next_target");
      if (next_target_it != instance.labels.end()) {
        out << " next_target=" << next_target_it->second;
      }
      const auto victims_it = instance.labels.find("naim.preemption.victims");
      if (victims_it != instance.labels.end()) {
        out << " preemption_victims=" << victims_it->second;
      }
      const auto defer_reason_it = instance.labels.find("naim.placement.defer_reason");
      if (defer_reason_it != instance.labels.end()) {
        out << " defer_reason=" << defer_reason_it->second;
      }
    }
    out << "\n";
  }
}

void ControllerPrintService::PrintSchedulerDecisionSummary(
    std::ostream& out,
    const naim::DesiredState& state) const {
  bool has_decisions = false;
  for (const auto& instance : state.instances) {
    if (instance.role != naim::InstanceRole::Worker) {
      continue;
    }
    if (instance.labels.find("naim.placement.decision") == instance.labels.end()) {
      continue;
    }
    if (!has_decisions) {
      out << "scheduler-decisions:\n";
      has_decisions = true;
    }
    out << "  - worker=" << instance.name;
    const auto decision_it = instance.labels.find("naim.placement.decision");
    if (decision_it != instance.labels.end()) {
      out << " decision=" << decision_it->second;
    }
    const auto next_action_it = instance.labels.find("naim.placement.next_action");
    if (next_action_it != instance.labels.end()) {
      out << " next_action=" << next_action_it->second;
    }
    const auto next_target_it = instance.labels.find("naim.placement.next_target");
    if (next_target_it != instance.labels.end()) {
      out << " next_target=" << next_target_it->second;
    }
    const auto victims_it = instance.labels.find("naim.preemption.victims");
    if (victims_it != instance.labels.end()) {
      out << " victims=" << victims_it->second;
    }
    const auto defer_reason_it = instance.labels.find("naim.placement.defer_reason");
    if (defer_reason_it != instance.labels.end()) {
      out << " defer_reason=" << defer_reason_it->second;
    }
    out << "\n";
  }
}

void ControllerPrintService::PrintRolloutGateSummary(
    std::ostream& out,
    const naim::SchedulingPolicyReport& scheduling_report) const {
  if (scheduling_report.rollout_actions.empty()) {
    return;
  }
  std::set<std::string> worker_names;
  std::set<std::string> node_names;
  for (const auto& action : scheduling_report.rollout_actions) {
    if (!action.worker_name.empty()) {
      worker_names.insert(action.worker_name);
    }
    if (!action.target_node_name.empty()) {
      node_names.insert(action.target_node_name);
    }
  }
  out << "rollout-gates:\n";
  out << "  gated_workers=" << worker_names.size()
      << " gated_nodes=" << node_names.size()
      << " deferred_actions=" << scheduling_report.rollout_actions.size() << "\n";
}

void ControllerPrintService::PrintPersistedRolloutActions(
    std::ostream& out,
    const std::vector<naim::RolloutActionRecord>& actions) const {
  out << "rollout-actions:\n";
  if (actions.empty()) {
    out << "  (empty)\n";
    return;
  }
  for (const auto& action : actions) {
    out << "  - id=" << action.id
        << " generation=" << action.desired_generation
        << " step=" << action.step
        << " worker=" << action.worker_name
        << " action=" << action.action
        << " target=" << action.target_node_name << ":" << action.target_gpu_device
        << " status=" << naim::ToString(action.status);
    if (!action.victim_worker_names.empty()) {
      out << " victims=";
      for (std::size_t index = 0; index < action.victim_worker_names.size(); ++index) {
        if (index > 0) {
          out << ",";
        }
        out << action.victim_worker_names[index];
      }
    }
    if (!action.reason.empty()) {
      out << " reason=" << action.reason;
    }
    out << "\n";
    if (!action.status_message.empty()) {
      out << "    message=" << action.status_message << "\n";
    }
  }
}

void ControllerPrintService::PrintNodeAvailabilityOverrides(
    std::ostream& out,
    const std::vector<naim::NodeAvailabilityOverride>& availability_overrides) const {
  out << "node-availability:\n";
  if (availability_overrides.empty()) {
    out << "  (empty)\n";
    return;
  }
  for (const auto& availability_override : availability_overrides) {
    out << "  - node=" << availability_override.node_name
        << " availability=" << naim::ToString(availability_override.availability)
        << " updated_at="
        << FormatDisplayTimestamp(availability_override.updated_at)
        << "\n";
    if (!availability_override.status_message.empty()) {
      out << "    message=" << availability_override.status_message << "\n";
    }
  }
}

void ControllerPrintService::PrintAssignmentDispatchSummary(
    std::ostream& out,
    const naim::DesiredState& desired_state,
    const std::map<std::string, naim::NodeAvailabilityOverride>& availability_overrides,
    const std::vector<naim::HostObservation>& observations,
    int stale_after_seconds) const {
  std::size_t schedulable_nodes = 0;
  std::vector<std::string> skipped_nodes;
  for (const auto& node : desired_state.nodes) {
    const auto availability =
        runtime_support_service_.ResolveNodeAvailability(availability_overrides, node.name);
    if (!IsNodeSchedulable(availability)) {
      skipped_nodes.push_back(node.name + "(" + naim::ToString(availability) + ")");
      continue;
    }
    const auto observed_gate_reason =
        ObservedSchedulingGateReason(observations, node.name, stale_after_seconds);
    if (observed_gate_reason.has_value()) {
      skipped_nodes.push_back(node.name + "(" + *observed_gate_reason + ")");
      continue;
    }
    ++schedulable_nodes;
  }
  out << "assignment-dispatch:\n";
  out << "  schedulable_nodes=" << schedulable_nodes << "/"
      << desired_state.nodes.size() << "\n";
  if (!skipped_nodes.empty()) {
    out << "  skipped_nodes=";
    for (std::size_t index = 0; index < skipped_nodes.size(); ++index) {
      if (index > 0) {
        out << ",";
      }
      out << skipped_nodes[index];
    }
    out << "\n";
  }
}

void ControllerPrintService::PrintHostAssignments(
    std::ostream& out,
    const std::vector<naim::HostAssignment>& assignments) const {
  out << "host-assignments:\n";
  if (assignments.empty()) {
    out << "  (empty)\n";
    return;
  }
  for (const auto& assignment : assignments) {
    std::size_t instance_count = 0;
    try {
      const auto desired_node_state =
          naim::DeserializeDesiredStateJson(assignment.desired_state_json);
      instance_count = desired_node_state.instances.size();
    } catch (const std::exception&) {
      instance_count = 0;
    }
    out << "  - id=" << assignment.id
        << " node=" << assignment.node_name
        << " plane=" << assignment.plane_name
        << " generation=" << assignment.desired_generation
        << " attempts=" << assignment.attempt_count << "/" << assignment.max_attempts
        << " type=" << assignment.assignment_type
        << " status=" << naim::ToString(assignment.status)
        << " instances=" << instance_count
        << " artifacts_root=" << assignment.artifacts_root << "\n";
    if (!assignment.status_message.empty()) {
      out << "    message=" << assignment.status_message << "\n";
    }
  }
}

bool ControllerPrintService::IsNodeSchedulable(naim::NodeAvailability availability) const {
  return availability == naim::NodeAvailability::Active;
}

std::optional<std::string> ControllerPrintService::ObservedSchedulingGateReason(
    const std::vector<naim::HostObservation>& observations,
    const std::string& node_name,
    int stale_after_seconds) const {
  const auto observation =
      runtime_support_service_.FindHostObservationForNode(observations, node_name);
  if (!observation.has_value()) {
    return std::nullopt;
  }
  if (observation->status == naim::HostObservationStatus::Failed) {
    return std::string("failed");
  }
  const auto age_seconds =
      runtime_support_service_.HeartbeatAgeSeconds(observation->heartbeat_at);
  if (runtime_support_service_.HealthFromAge(age_seconds, stale_after_seconds) == "stale") {
    return std::string("stale");
  }
  const auto runtime_status = runtime_support_service_.ParseRuntimeStatus(*observation);
  if (runtime_status.has_value() && runtime_status->runtime_phase == "failed") {
    return std::string("runtime-failed");
  }
  const auto gpu_telemetry = runtime_support_service_.ParseGpuTelemetry(*observation);
  if (gpu_telemetry.has_value() && gpu_telemetry->degraded) {
    return std::string("telemetry-degraded");
  }
  return std::nullopt;
}

}  // namespace naim::controller
