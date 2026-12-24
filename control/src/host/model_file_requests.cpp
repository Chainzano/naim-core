#include "naim/control/host/model_file_requests.h"

#include <algorithm>
#include <cstdint>
#include <optional>

#include "naim/control/host/node_storage_files.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr std::uintmax_t kMaxChunkBytes = 4ULL * 1024ULL * 1024ULL;

}  // namespace

const ModelFileRequests::Kind ModelFileRequests::kChunk{
    "model-artifact-read-chunk",
    "model-transfer:",
    "queued model artifact chunk read",
    "Model artifact chunk queued",
    "Waiting for storage node to read the model artifact chunk.",
    "failed to resolve queued model artifact assignment",
    "model artifact chunk assignment not found",
    "model artifact chunk assignment belongs to another requester"};

const ModelFileRequests::Kind ModelFileRequests::kManifest{
    "model-artifact-build-manifest",
    "model-manifest:",
    "queued model artifact manifest build",
    "Model artifact manifest queued",
    "Waiting for storage node to build the model artifact manifest.",
    "failed to resolve queued model artifact manifest assignment",
    "model artifact manifest assignment not found",
    "model artifact manifest assignment belongs to another requester"};

ModelFileRequests::ModelFileRequests(naim::ControllerStore& store) : store_(store) {}

ServiceResult ModelFileRequests::RequestChunk(const std::string& node_name,
                                              const json& body) const {
  if (IsForOtherNode(node_name, body)) {
    return OtherNode();
  }
  const auto path = NodeStorageFiles::NormalPath(body.value("source_path", std::string{}));
  const auto source = NodeStorageFiles(store_).FindModelSource(
      body.value("source_node_name", std::string{}), path);
  if (!source.has_value()) {
    return Answer("not_found", "model artifact source node not found or not eligible");
  }
  const auto number = [&](const char* field, std::uintmax_t fallback) {
    return body.contains(field) && body.at(field).is_number_unsigned()
               ? body.at(field).get<std::uintmax_t>()
               : fallback;
  };
  auto max_bytes = number("max_bytes", kMaxChunkBytes);
  if (max_bytes == 0 || max_bytes > kMaxChunkBytes) {
    max_bytes = kMaxChunkBytes;
  }
  return Enqueue(
      kChunk, node_name, *source, path,
      json{{"requester_assignment_id", NodeStorageFiles::RequesterAssignment(body)},
           {"source_path", path}, {"offset", number("offset", 0)}, {"max_bytes", max_bytes}});
}

ServiceResult ModelFileRequests::ReadChunk(const std::string& node_name, const json& body) const {
  return Read(kChunk, node_name, body);
}

ServiceResult ModelFileRequests::RequestManifest(const std::string& node_name,
                                                 const json& body) const {
  if (IsForOtherNode(node_name, body)) {
    return OtherNode();
  }
  const auto paths = ReadSourcePaths(body);
  if (paths.empty()) {
    return Answer("bad_request", "model artifact manifest request is missing source_paths");
  }
  const auto source = NodeStorageFiles(store_).FindModelSource(
      body.value("source_node_name", std::string{}), paths.front());
  if (!source.has_value()) {
    return Answer("not_found", "model artifact source node not found or not eligible");
  }
  const auto host = store_.LoadRegisteredHost(*source);
  if (!host.has_value() ||
      !std::all_of(paths.begin(), paths.end(), [&](const std::string& path) {
        return NodeStorageFiles::CanSend(*host, path);
      })) {
    return Answer("not_found", "one or more model artifact source paths are not eligible");
  }
  return Enqueue(kManifest, node_name, *source, paths.front(),
                 json{{"requester_assignment_id", NodeStorageFiles::RequesterAssignment(body)},
                      {"source_paths", paths}});
}

ServiceResult ModelFileRequests::ReadManifest(const std::string& node_name,
                                              const json& body) const {
  return Read(kManifest, node_name, body);
}

ServiceResult ModelFileRequests::Enqueue(const Kind& kind, const std::string& node_name,
                                         const std::string& source_node, const std::string& path,
                                         const json& work) const {
  const auto scope = NodeStorageFiles(store_).ReadScope(
      node_name, NodeStorageFiles::RequesterAssignment(work), source_node, ReadSourcePaths(work));
  if (scope.empty()) return Answer("denied", "No active assignment permits this read.");
  const auto transfer_id = naim::RandomTokenBase64(18);
  json payload = work;
  payload["transfer_id"] = transfer_id;
  payload["source_node_name"] = source_node;
  json desired = payload;
  desired["read_scope"] = scope;
  desired["requester_node_name"] = node_name;

  naim::HostAssignment assignment;
  assignment.node_name = source_node;
  assignment.plane_name = kind.plane_prefix + transfer_id;
  assignment.desired_generation = 0;
  assignment.max_attempts = 3;
  assignment.assignment_type = kind.assignment_type;
  assignment.desired_state_json = desired.dump();
  assignment.artifacts_root = path;
  assignment.status_message = kind.queued_message;
  assignment.progress_json =
      json{{"phase", "queued"}, {"title", kind.title}, {"detail", kind.detail}, {"percent", 0}}
          .dump();
  store_.EnqueueHostAssignments({assignment}, "");

  for (const auto& candidate :
       store_.LoadHostAssignments(source_node, std::nullopt, assignment.plane_name)) {
    const json stored = json::parse(candidate.desired_state_json, nullptr, false);
    if (stored.is_object() && stored.value("transfer_id", std::string{}) == transfer_id) {
      payload["service"] = "naim-controller";
      payload["status"] = "queued";
      payload["assignment_id"] = candidate.id;
      return ServiceResult{ServiceOutcome::Ok, payload};
    }
  }
  return Answer("internal_error", kind.queue_failed);
}

ServiceResult ModelFileRequests::Read(const Kind& kind, const std::string& node_name,
                                      const json& body) const {
  if (IsForOtherNode(node_name, body)) {
    return OtherNode();
  }
  const auto assignment = store_.LoadHostAssignment(body.value("assignment_id", 0));
  if (!assignment.has_value() || assignment->assignment_type != kind.assignment_type) {
    return Answer("not_found", kind.not_found);
  }
  const json desired = json::parse(assignment->desired_state_json, nullptr, false);
  if (!desired.is_object() ||
      desired.value("requester_node_name", std::string{}) != node_name) {
    return ServiceResult{ServiceOutcome::Forbidden,
                         json{{"status", "forbidden"}, {"message", kind.other_requester}}};
  }
  const auto scope = NodeStorageFiles(store_).ReadScope(
      node_name, NodeStorageFiles::RequesterAssignment(desired), assignment->node_name,
      ReadSourcePaths(desired));
  if (scope.empty() || scope != desired.value("read_scope", ""))
    return Answer("denied", "The read assignment is no longer active.");
  json progress = json::parse(assignment->progress_json, nullptr, false);
  if (!progress.is_object()) {
    progress = json::object();
  }
  return ServiceResult{ServiceOutcome::Ok,
                       json{{"service", "naim-controller"},
                            {"status", naim::ToString(assignment->status)},
                            {"assignment_id", assignment->id},
                            {"source_node_name", assignment->node_name},
                            {"status_message", assignment->status_message},
                            {"progress", progress}}};
}

bool ModelFileRequests::IsForOtherNode(const std::string& node_name, const json& body) {
  return body.value("requester_node_name", node_name) != node_name;
}

std::vector<std::string> ModelFileRequests::ReadSourcePaths(const json& body) {
  std::vector<std::string> paths;
  if (body.contains("source_paths")) {
    if (!body.at("source_paths").is_array()) return {};
    for (const auto& item : body.at("source_paths")) {
      if (!item.is_string()) return {};
      const auto path = NodeStorageFiles::NormalPath(item.get<std::string>());
      if (path.empty()) return {};
      paths.push_back(path);
    }
  }
  if (paths.empty()) {
    const auto path = NodeStorageFiles::NormalPath(body.value("source_path", std::string{}));
    if (!path.empty()) {
      paths.push_back(path);
    }
  }
  std::sort(paths.begin(), paths.end());
  paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
  return paths;
}

ServiceResult ModelFileRequests::OtherNode() {
  return ServiceResult{
      ServiceOutcome::Forbidden,
      json{{"status", "forbidden"},
           {"message", "requester_node_name does not match host session"}}};
}

ServiceResult ModelFileRequests::Answer(const std::string& status, const std::string& message) {
  return ServiceResult{
      ServiceOutcome::Ok,
      json{{"service", "naim-controller"}, {"status", status}, {"message", message}}};
}

}  // namespace naim::controller
