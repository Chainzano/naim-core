#include "naim/control/host/managed_release_rollout.h"

#include <fstream>
#include <map>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/control/model/model_library_node_placement.h"
#include "naim/core/node_program.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

namespace {

using nlohmann::json;

constexpr std::string_view kHostdReleasePlaneName = "system:hostd-release";
constexpr std::string_view kHostdSelfUpdateAssignmentType = "hostd-self-update";
constexpr std::string_view kKnowledgeVaultApplyAssignmentType = "knowledge-vault-apply";

// The GPU backend that each node reports. A node without GPU telemetry is not
// in the map: it runs the build of the release backend and keeps it.
std::map<std::string, std::string> ReportedBackends(const naim::ControllerStore& store) {
  std::map<std::string, std::string> backends;
  for (const auto& observation : store.LoadHostObservations()) {
    if (observation.gpu_telemetry_json.empty()) {
      continue;
    }
    try {
      // An older hostd reports no backend field; the source of its telemetry
      // tells the backend.
      const auto backend =
          naim::DeserializeGpuTelemetryJson(observation.gpu_telemetry_json).ReportedBackend();
      if (!backend.empty()) {
        backends[observation.node_name] = backend;
      }
    } catch (const std::exception&) {
      // Unreadable telemetry is the same as no telemetry.
    }
  }
  return backends;
}

}  // namespace

struct ManagedReleaseRollout::Plan {
  ReleaseImages images;
  std::string source;
  std::string notify_at;
  std::vector<naim::HostAssignment> assignments;
  json targeted_nodes = json::array();
  json skipped_nodes = json::array();
  json vaults = json::array();
  json skipped_vaults = json::array();
};

ManagedReleaseRollout::ManagedReleaseRollout(std::string db_path) : db_path_(std::move(db_path)) {}

json ManagedReleaseRollout::LoadManifest(const std::string& path) {
  std::ifstream input(path);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open release manifest '" + path + "'");
  }
  return json::parse(input, nullptr, true, true);
}

json ManagedReleaseRollout::ParseObject(const std::string& text) {
  if (text.empty()) {
    return json::object();
  }
  const auto parsed = json::parse(text, nullptr, false);
  return parsed.is_object() ? parsed : json::object();
}

std::string ManagedReleaseRollout::Absence(const std::optional<RegisteredHostRecord>& host) {
  if (!host || host->registration_state != "registered") {
    return "node_not_registered";
  }
  // The session state of a node that went away stays "connected".
  const auto summary = ModelLibraryNodePlacement::BuildSummary(*host);
  return ModelLibraryNodePlacement::HasFreshSession(summary) ? "" : "node_not_connected";
}

void ManagedReleaseRollout::AddAssignment(Plan& plan, const std::string& node_name,
                                          const std::string& plane_name, const std::string& type,
                                          const json& payload, const std::string& message) {
  naim::HostAssignment assignment;
  assignment.node_name = node_name;
  assignment.plane_name = plane_name;
  assignment.desired_generation = 0;
  assignment.max_attempts = 3;
  assignment.assignment_type = type;
  assignment.desired_state_json = payload.dump();
  assignment.status = naim::HostAssignmentStatus::Pending;
  assignment.status_message = message;
  plan.assignments.push_back(std::move(assignment));
}

void ManagedReleaseRollout::PlanNodes(ControllerStore& store, Plan& plan) const {
  if (!plan.images.UpdatesNodes()) {
    return;
  }
  const auto backends = ReportedBackends(store);
  for (const auto& host : store.LoadRegisteredHosts(std::nullopt)) {
    if (host.registration_state != "registered") {
      continue;
    }
    const auto reported = backends.find(host.node_name);
    const auto backend =
        reported == backends.end() ? plan.images.gpu_backend() : reported->second;
    // A naim-hostd of an earlier release does not report its program.
    const auto program = ParseObject(host.capabilities_json)
                             .value("program", std::string(NodeProgram::kHostd));
    auto reason = Absence(host);
    if (reason.empty() && !plan.images.ForNode(program, backend)) {
      reason = "no_image";
    }
    if (!reason.empty()) {
      plan.skipped_nodes.push_back({{"node_name", host.node_name},
                                    {"program", program},
                                    {"gpu_backend", backend},
                                    {"reason", reason}});
      continue;
    }
    // A node takes the image of its program. Both are here if the release has
    // them: a node can change its program before it does the assignment.
    json payload{{"release_tag", plan.images.tag()},
                 {"notify_at", plan.notify_at},
                 {"source_manifest_path", plan.source}};
    if (const auto image = plan.images.ForNode(NodeProgram::kHostd, backend)) {
      payload["hostd_image"] = *image;
    }
    if (const auto image = plan.images.ForNode(NodeProgram::kNaimCli, backend)) {
      payload["cli_image"] = *image;
    }
    AddAssignment(plan, host.node_name, std::string(kHostdReleasePlaneName),
                  std::string(kHostdSelfUpdateAssignmentType), payload,
                  "queued node program update for release " + plan.images.tag());
    plan.targeted_nodes.push_back(host.node_name);
  }
}

void ManagedReleaseRollout::PlanKnowledgeVaults(ControllerStore& store, Plan& plan) const {
  const auto image = plan.images.KnowledgeRuntime();
  if (!image) {
    return;
  }
  const auto message = "queued knowledge vault refresh for release " + plan.images.tag();
  const KnowledgeVaultServiceRepository repository;
  for (auto record : repository.LoadServices(db_path_)) {
    const auto reason = Absence(store.LoadRegisteredHost(record.node_name));
    if (!reason.empty()) {
      plan.skipped_vaults.push_back({{"service_id", record.service_id},
                                     {"node_name", record.node_name},
                                     {"reason", reason}});
      continue;
    }
    auto desired_state = ParseObject(record.desired_state_json);
    desired_state["service_id"] = record.service_id;
    desired_state["node_name"] = record.node_name;
    desired_state["image"] = *image;
    desired_state["endpoint_host"] = record.endpoint_host;
    desired_state["endpoint_port"] = record.endpoint_port;
    desired_state["release_tag"] = plan.images.tag();
    desired_state["source_manifest_path"] = plan.source;

    record.image = *image;
    record.desired_state_json = desired_state.dump();
    record.status = "starting";
    record.status_message = message;
    repository.UpsertService(db_path_, record);

    AddAssignment(plan, record.node_name, "knowledge-vault:" + record.service_id,
                  std::string(kKnowledgeVaultApplyAssignmentType), desired_state, message);
    plan.vaults.push_back({{"service_id", record.service_id},
                           {"node_name", record.node_name},
                           {"image", record.image}});
  }
}

json ManagedReleaseRollout::Start(const json& manifest, const std::string& source,
                                  const std::optional<std::string>& status_message) const {
  Plan plan{.images = ReleaseImages(manifest),
            .source = source,
            .notify_at = ControllerTimeSupport::UtcNowSqlTimestamp()};
  const auto& tag = plan.images.tag();

  naim::ControllerStore store(db_path_);
  store.Initialize();
  PlanNodes(store, plan);
  PlanKnowledgeVaults(store, plan);
  if (!plan.assignments.empty()) {
    store.EnqueueHostAssignments(plan.assignments,
                                 "superseded by managed release rollout " + tag);
  }

  json summary{{"release_tag", tag},
               {"targeted_nodes", plan.targeted_nodes},
               {"skipped_nodes", plan.skipped_nodes},
               {"knowledge_vault_services", plan.vaults},
               {"skipped_knowledge_vault_services", plan.skipped_vaults}};
  const auto& backend = plan.images.gpu_backend();
  if (const auto image = plan.images.ForNode(NodeProgram::kHostd, backend)) {
    summary["hostd_image"] = *image;
  }
  if (const auto image = plan.images.ForNode(NodeProgram::kNaimCli, backend)) {
    summary["cli_image"] = *image;
  }
  naim::EventRecord event;
  event.plane_name = std::string(kHostdReleasePlaneName);
  event.category = "release";
  event.event_type = "managed-release-rollout-enqueued";
  event.severity = "info";
  event.message =
      status_message.value_or("controller queued managed release rollout for " + tag);
  event.payload_json = summary.dump();
  store.AppendEvent(event);

  auto result = std::move(summary);
  result["service"] = "naim-controller";
  result["notify_at"] = plan.notify_at;
  result["targeted_count"] = plan.targeted_nodes.size();
  result["managed_assignment_count"] = plan.assignments.size();
  result["knowledge_vault_apply_count"] = plan.vaults.size();
  if (const auto image = plan.images.KnowledgeRuntime()) {
    result["knowledge_runtime_image"] = *image;
  }
  return result;
}

}  // namespace naim::controller
