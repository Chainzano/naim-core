#include "naim/control/host/managed_release_rollout.h"

#include <fstream>
#include <map>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

namespace {

using nlohmann::json;

constexpr std::string_view kHostdReleasePlaneName = "system:hostd-release";
constexpr std::string_view kHostdSelfUpdateAssignmentType = "hostd-self-update";
constexpr std::string_view kKnowledgeVaultApplyAssignmentType = "knowledge-vault-apply";

}  // namespace

ManagedReleaseRollout::ManagedReleaseRollout(std::string db_path) : db_path_(std::move(db_path)) {}

json ManagedReleaseRollout::LoadManifest(const std::string& path) {
  std::ifstream input(path);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open release manifest '" + path + "'");
  }
  return json::parse(input, nullptr, true, true);
}

void ManagedReleaseRollout::CheckManifest(const json& manifest) {
  if (!manifest.is_object()) {
    throw std::invalid_argument("release manifest must be a JSON object");
  }
  if (!manifest.contains("tag") || !manifest.at("tag").is_string()) {
    throw std::invalid_argument("release manifest is missing string field 'tag'");
  }
  if (!manifest.contains("images") || !manifest.at("images").is_object()) {
    throw std::invalid_argument("release manifest is missing object field 'images'");
  }
  const auto& images = manifest.at("images");
  if (!images.contains("hostd") || !images.at("hostd").is_string()) {
    throw std::invalid_argument("release manifest is missing string field 'images.hostd'");
  }
  if (manifest.contains("gpu_backend") && !manifest.at("gpu_backend").is_string()) {
    throw std::invalid_argument("release manifest field 'gpu_backend' must be a string");
  }
}

json ManagedReleaseRollout::ParseObject(const std::string& text) {
  if (text.empty()) {
    return json::object();
  }
  const auto parsed = json::parse(text, nullptr, false);
  return parsed.is_object() ? parsed : json::object();
}

json ManagedReleaseRollout::Start(
    const json& manifest,
    const std::string& source,
    const std::optional<std::string>& status_message) const {
  CheckManifest(manifest);
  const std::string release_tag = manifest.at("tag").get<std::string>();
  const std::string hostd_image = manifest.at("images").at("hostd").get<std::string>();
  const auto knowledge_image_it = manifest.at("images").find("knowledge-runtime");
  const std::optional<std::string> knowledge_image =
      (knowledge_image_it != manifest.at("images").end() && knowledge_image_it->is_string())
          ? std::make_optional(knowledge_image_it->get<std::string>())
          : std::nullopt;
  const std::string now = ControllerTimeSupport::UtcNowSqlTimestamp();

  naim::ControllerStore store(db_path_);
  store.Initialize();

  // Each GPU backend has its own hostd build. images.hostd is the build of the
  // release backend (manifest gpu_backend, default cuda). A host that reports
  // another backend gets images.hostd-<backend>, or no update when the release
  // has no such build. An older hostd reports no backend field; its telemetry
  // source tells the backend. A host without GPU telemetry runs the release
  // build and keeps it.
  const std::string release_backend = manifest.value("gpu_backend", std::string("cuda"));
  std::map<std::string, std::string> host_backends;
  for (const auto& observation : store.LoadHostObservations()) {
    if (observation.gpu_telemetry_json.empty()) {
      continue;
    }
    try {
      const auto backend =
          naim::DeserializeGpuTelemetryJson(observation.gpu_telemetry_json).ReportedBackend();
      if (!backend.empty()) {
        host_backends[observation.node_name] = backend;
      }
    } catch (const std::exception&) {
      // Unreadable telemetry: the host keeps the release backend below.
    }
  }

  std::vector<naim::HostAssignment> assignments;
  json targeted_nodes = json::array();
  json skipped_nodes = json::array();
  json knowledge_vault_services = json::array();
  for (const auto& host : store.LoadRegisteredHosts(std::nullopt)) {
    if (host.registration_state != "registered" || host.session_state != "connected") {
      continue;
    }
    const auto backend_it = host_backends.find(host.node_name);
    const std::string backend =
        backend_it == host_backends.end() ? release_backend : backend_it->second;
    std::string host_image = hostd_image;
    if (backend != release_backend) {
      const auto image_it = manifest.at("images").find("hostd-" + backend);
      if (image_it == manifest.at("images").end() || !image_it->is_string()) {
        skipped_nodes.push_back(json{{"node_name", host.node_name}, {"gpu_backend", backend}});
        continue;
      }
      host_image = image_it->get<std::string>();
    }
    naim::HostAssignment assignment;
    assignment.node_name = host.node_name;
    assignment.plane_name = std::string(kHostdReleasePlaneName);
    assignment.desired_generation = 0;
    assignment.max_attempts = 3;
    assignment.assignment_type = std::string(kHostdSelfUpdateAssignmentType);
    assignment.desired_state_json = json{
        {"release_tag", release_tag},
        {"hostd_image", host_image},
        {"notify_at", now},
        {"source_manifest_path", source},
    }.dump();
    assignment.status = naim::HostAssignmentStatus::Pending;
    assignment.status_message = "queued hostd self-update for release " + release_tag;
    assignments.push_back(std::move(assignment));
    targeted_nodes.push_back(host.node_name);
  }

  if (knowledge_image.has_value()) {
    KnowledgeVaultServiceRepository repository;
    for (auto record : repository.LoadServices(db_path_)) {
      if (record.node_name.empty()) {
        continue;
      }
      const auto host = store.LoadRegisteredHost(record.node_name);
      if (!host.has_value() || host->registration_state != "registered" ||
          host->session_state != "connected") {
        continue;
      }

      auto desired_state = ParseObject(record.desired_state_json);
      desired_state["service_id"] = record.service_id;
      desired_state["node_name"] = record.node_name;
      desired_state["image"] = *knowledge_image;
      desired_state["endpoint_host"] = record.endpoint_host;
      desired_state["endpoint_port"] = record.endpoint_port;
      desired_state["release_tag"] = release_tag;
      desired_state["source_manifest_path"] = source;

      record.image = *knowledge_image;
      record.desired_state_json = desired_state.dump();
      record.status = "starting";
      record.status_message = "queued knowledge vault refresh for release " + release_tag;
      repository.UpsertService(db_path_, record);

      naim::HostAssignment assignment;
      assignment.node_name = record.node_name;
      assignment.plane_name = "knowledge-vault:" + record.service_id;
      assignment.desired_generation = 0;
      assignment.max_attempts = 3;
      assignment.assignment_type = std::string(kKnowledgeVaultApplyAssignmentType);
      assignment.desired_state_json = record.desired_state_json;
      assignment.status = naim::HostAssignmentStatus::Pending;
      assignment.status_message = "queued knowledge vault refresh for release " + release_tag;
      assignments.push_back(std::move(assignment));

      knowledge_vault_services.push_back(json{
          {"service_id", record.service_id},
          {"node_name", record.node_name},
          {"image", record.image},
      });
    }
  }

  if (!assignments.empty()) {
    store.EnqueueHostAssignments(
        assignments,
        "superseded by managed release rollout " + release_tag);
  }
  store.AppendEvent(naim::EventRecord{
      0,
      std::string(kHostdReleasePlaneName),
      "",
      "",
      std::nullopt,
      std::nullopt,
      "release",
      "managed-release-rollout-enqueued",
      "info",
      status_message.value_or("controller queued managed release rollout for " + release_tag),
      json{
          {"release_tag", release_tag},
          {"hostd_image", hostd_image},
          {"targeted_nodes", targeted_nodes},
          {"skipped_nodes", skipped_nodes},
          {"knowledge_vault_services", knowledge_vault_services},
      }.dump(),
      "",
  });

  json result{
      {"service", "naim-controller"},
      {"release_tag", release_tag},
      {"hostd_image", hostd_image},
      {"notify_at", now},
      {"targeted_nodes", targeted_nodes},
      {"targeted_count", targeted_nodes.size()},
      {"skipped_nodes", skipped_nodes},
      {"managed_assignment_count", assignments.size()},
      {"knowledge_vault_services", knowledge_vault_services},
      {"knowledge_vault_apply_count", knowledge_vault_services.size()},
  };
  if (knowledge_image.has_value()) {
    result["knowledge_runtime_image"] = *knowledge_image;
  }
  return result;
}

}  // namespace naim::controller
