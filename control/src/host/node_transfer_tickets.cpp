#include "naim/control/host/node_transfer_tickets.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <utility>

#include "naim/control/host/node_peer_links.h"
#include "naim/control/host/node_storage_files.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/training/training_native_artifacts.h"
#include "naim/runtime/peer_image_policy.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/state_json_settings_codecs.h"
#include "naim/storage/upload_paths.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr std::uintmax_t kMaxChunkBytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxPathBytes = 64U * 1024U;
constexpr std::uintmax_t kMaxBatchBytes = 8 * 1024 * 1024;
constexpr int kFileTicketSeconds = 7200;
// One image goes in one stream; a slow LAN sends 10 GB in less than 30 minutes.
constexpr int kImageTicketSeconds = 1800;

bool AllowsUpload(const naim::HostAssignment& assignment,
                  const naim::FileUploadTicketRecord& ticket) {
  const auto& path = ticket.target_relative_path;
  const auto& target = ticket.target_node_name;
  const auto& type = assignment.assignment_type;
  if (type != "apply-node-state" && type != "model-training-run" &&
      type != "model-training-workspace-release") return false;
  const auto data = json::parse(assignment.desired_state_json, nullptr, false);
  if (!data.is_object()) return false;
  try {
    if (type == "apply-node-state") {
      const auto model = naim::StateJsonSettingsCodecs::BootstrapModelSpecFromJson(
          data.at("bootstrap_model"));
      if (!model.writeback_enabled || model.model_id.empty() || ticket.purpose != "file" ||
          (!ticket.if_missing && model.writeback_if_missing) ||
          target != model.writeback_target_node_name.value_or(model.source_node_name.value_or("")))
        return false;
      const auto filename = storage::ModelTargetFilename(model);
      return !filename.empty() &&
             path == storage::PreparedUploadPath(model, storage::PreparedFilename(model, filename));
    }
    if (!ticket.if_missing) return false;
    if (type == "model-training-workspace-release") {
      const auto& plan = data.at("plan");
      const auto root = plan.at("records_relative_root").get<std::string>();
      return ticket.purpose == "file" && target == plan.at("storage_node_name").get<std::string>() &&
             root.starts_with("training/workspace-records/") &&
             (path == root + "/workspace-records.json" || path.starts_with(root + "/files/"));
    }
    const auto& publication = data.at("training_config").at("storage_publication");
    if (target != publication.at("node_name").get<std::string>()) return false;
    const auto root = publication.at("relative_root").get<std::string>() + "/" +
                      data.at("job_id").get<std::string>() + "/assignment-" +
                      std::to_string(assignment.id);
    if (publication.value("format", "") != "files-v2")
      return ticket.purpose == "file" && path == root + ".tar";
    // The receiver checks each batch path against the ticket-bound manifest.
    return ticket.purpose == "batch-v1" || storage::IsArtifactUpload(path, ticket.sha256) ||
           path == root + "/reports/" + ticket.sha256 + ".json";
  } catch (const json::exception&) {
    return false;
  }
}

// Keep the random secret and bind the stored ticket to one claim attempt.
std::string UploadScope(naim::ControllerStore& store,
                        const naim::FileUploadTicketRecord& ticket, int assignment_id,
                        int* cache_seconds = nullptr) {
  const auto assignment = store.LoadActiveTransferAssignment(
      ticket.uploader_node_name, assignment_id, cache_seconds);
  if (!assignment || !AllowsUpload(*assignment, ticket)) return {};
  return "u" + std::to_string(assignment->id) + "-" +
         std::to_string(assignment->attempt_count) + "-";
}

int TicketAssignment(const std::string& id, char kind) {
  if (!id.starts_with(kind)) return 0;
  int assignment_id = 0;
  const auto end = id.data() + id.size();
  const auto parsed = std::from_chars(id.data() + 1, end, assignment_id);
  if (parsed.ec != std::errc{} || parsed.ptr == end || *parsed.ptr != '-' || assignment_id <= 0)
    return 0;
  return assignment_id;
}

bool CurrentUpload(naim::ControllerStore& store, const naim::FileUploadTicketRecord& ticket,
                   int* cache_seconds) {
  const auto& id = ticket.ticket_id;
  const int assignment_id = TicketAssignment(id, 'u');
  if (!assignment_id) return false;
  const auto scope = UploadScope(store, ticket, assignment_id, cache_seconds);
  return !scope.empty() && id.starts_with(scope);
}

}  // namespace

NodeTransferTickets::NodeTransferTickets(std::string db_path, naim::ControllerStore& store)
    : db_path_(std::move(db_path)), store_(store) {}

ServiceResult NodeTransferTickets::IssueFiles(const std::string& node_name,
                                              const json& body) const {
  const auto requester = body.value("requester_node_name", node_name);
  const auto source_name = body.value("source_node_name", std::string{});
  if (requester != node_name || source_name.empty()) {
    return BadRequest("invalid requester_node_name or source_node_name");
  }
  const auto requested = body.value("source_paths", json::array());
  const auto source = store_.LoadRegisteredHost(source_name);
  if (!source.has_value() || !NodeStorageFiles::CanSend(*source) || !requested.is_array() ||
      requested.empty() || requested.size() > 256) {
    return BadRequest("Select bounded file paths on a connected storage node.");
  }
  const auto source_paths = ReadSourcePaths(*source, requested);
  if (!source_paths.refusal.empty()) {
    return BadRequest(source_paths.refusal);
  }
  const auto scope = NodeStorageFiles(store_).ReadScope(
      requester, NodeStorageFiles::RequesterAssignment(body), source_name, source_paths.paths);
  if (scope.empty()) return Answer("denied", "No active assignment permits this read.");
  const auto endpoint = NodePeerLinks(store_).DirectEndpoint(requester, source_name);
  if (!endpoint.has_value()) {
    return Answer("not_available", "source node is not directly reachable over LAN");
  }
  naim::FileTransferTicketRecord ticket;
  ticket.ticket_id = scope + naim::RandomTokenBase64(32);
  ticket.source_node_name = source_name;
  ticket.requester_node_name = requester;
  ticket.source_paths_json = json(source_paths.paths).dump();
  ticket.expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(kFileTicketSeconds);
  ticket.max_chunk_bytes = kMaxChunkBytes;
  store_.InsertFileTransferTicket(ticket);
  return ServiceResult{
      ServiceOutcome::Ok,
      json{{"service", "naim-controller"},
           {"status", "issued"},
           {"reuse_manifests", body.value("batch", false)
                                   ? TrainingStorageReuseHints(store_, db_path_, node_name)
                                   : json::array()},
           {"ticket_id", ticket.ticket_id},
           {"source_node_name", ticket.source_node_name},
           {"requester_node_name", ticket.requester_node_name},
           {"source_paths", source_paths.paths},
           {"source_endpoint", *endpoint},
           {"expires_at", ticket.expires_at},
           {"max_chunk_bytes", ticket.max_chunk_bytes}}};
}

ServiceResult NodeTransferTickets::IssueImage(const std::string& node_name,
                                              const json& body) const {
  const auto source_name = body.value("source_node_name", std::string{});
  const auto image = body.value("image", std::string{});
  const auto source = source_name.empty() || source_name == node_name
                          ? std::nullopt
                          : store_.LoadRegisteredHost(source_name);
  if (!source.has_value() || source->registration_state != "registered" ||
      source->session_state != "connected" || source->public_key_base64.empty() ||
      !naim::PeerImagePolicy::IsTransferable(image)) {
    return BadRequest("Select a NAIM release image on another connected host.");
  }
  const auto endpoint = NodePeerLinks(store_).DirectEndpoint(node_name, source_name);
  if (!endpoint || !naim::PeerImagePolicy::IsDirectEndpoint(*endpoint)) {
    return Answer("not_available", "source node is not directly reachable over LAN");
  }
  naim::FileTransferTicketRecord ticket;
  ticket.ticket_id = naim::RandomTokenBase64(32);
  ticket.source_node_name = source_name;
  ticket.requester_node_name = node_name;
  ticket.source_paths_json = json::array({naim::PeerImagePolicy::TicketEntry(image)}).dump();
  ticket.expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(kImageTicketSeconds);
  store_.InsertFileTransferTicket(ticket);
  return ServiceResult{ServiceOutcome::Ok,
                       json{{"service", "naim-controller"},
                            {"status", "issued"},
                            {"ticket_id", ticket.ticket_id},
                            {"source_node_name", ticket.source_node_name},
                            {"requester_node_name", ticket.requester_node_name},
                            {"image", image},
                            {"source_public_key_base64", source->public_key_base64},
                            {"source_endpoint", *endpoint},
                            {"expires_at", ticket.expires_at}}};
}

ServiceResult NodeTransferTickets::CheckDownload(const std::string& node_name,
                                                 const json& body) const {
  const auto ticket = store_.LoadFileTransferTicket(body.value("ticket_id", std::string{}));
  if (!ticket.has_value() || ticket->source_node_name != node_name) {
    return Answer("denied", "ticket not found for this source node");
  }
  if (!IsValid(ticket->expires_at)) {
    return Answer("expired", "ticket expired");
  }
  const auto source_paths = json::parse(ticket->source_paths_json, nullptr, false);
  if (!source_paths.is_array() || source_paths.empty() ||
      !std::all_of(source_paths.begin(), source_paths.end(), [](const auto& p) { return p.is_string(); }))
    return Answer("denied", "Invalid ticket paths.");
  const auto& fingerprint = ticket->requester_controller_fingerprint;
  const bool image = source_paths.size() == 1 &&
                     source_paths.front().get<std::string>().starts_with("naim-image:");
  int cache_seconds = 0;
  if (fingerprint.empty() && !image) {
    const auto scope = NodeStorageFiles(store_).ReadScope(
        ticket->requester_node_name, TicketAssignment(ticket->ticket_id, 'r'),
        node_name, source_paths.get<std::vector<std::string>>(), &cache_seconds);
    if (scope.empty() || !ticket->ticket_id.starts_with(scope))
      return Answer("denied", "The read assignment is no longer active.");
  }
  store_.MarkFileTransferTicketValidated(ticket->ticket_id,
                                         ControllerTimeSupport::UtcNowSqlTimestamp());
  return ServiceResult{ServiceOutcome::Ok,
                       json{{"service", "naim-controller"},
                            {"status", "valid"},
                            {"cache_seconds", cache_seconds},
                            {"ticket_id", ticket->ticket_id},
                            {"source_node_name", ticket->source_node_name},
                            {"requester_node_name", ticket->requester_node_name},
                            {"requester_controller_fingerprint", fingerprint},
                            {"requester_kind", fingerprint.empty() ? "worker" : "controller"},
                            {"source_paths", source_paths},
                            {"expires_at", ticket->expires_at},
                            {"max_chunk_bytes", ticket->max_chunk_bytes}}};
}

ServiceResult NodeTransferTickets::IssueUpload(const std::string& node_name,
                                               const json& body) const {
  naim::FileUploadTicketRecord ticket;
  ticket.uploader_node_name = body.value("uploader_node_name", node_name);
  ticket.target_node_name = body.value("target_node_name", std::string{});
  ticket.target_relative_path = body.value("target_relative_path", std::string{});
  ticket.sha256 = body.value("sha256", std::string{});
  const auto size = body.value("size_bytes", json(nullptr));
  const bool valid_size = size.is_number_integer() && size >= 0 &&
                          size <= std::numeric_limits<std::int64_t>::max();
  ticket.size_bytes = valid_size ? size.get<std::uintmax_t>() : 0;
  ticket.if_missing = body.value("if_missing", true);
  ticket.purpose = body.value("purpose", std::string("file"));
  if (ticket.uploader_node_name != node_name || !valid_size || !IsValidUpload(ticket)) {
    return BadRequest("invalid uploader, target, path, sha256, or size");
  }
  const auto id = body.value("assignment_id", json(nullptr));
  if (!id.is_number_integer() || id <= 0 || id > std::numeric_limits<int>::max())
    return BadRequest("A positive upload assignment_id is required.");
  const auto scope = UploadScope(store_, ticket, id.get<int>());
  if (scope.empty()) return Answer("denied", "No active assignment permits this upload.");
  const auto endpoint =
      NodePeerLinks(store_).DirectEndpoint(ticket.uploader_node_name, ticket.target_node_name);
  if (!endpoint.has_value()) {
    return Answer("not_available", "target node is not directly reachable over LAN");
  }
  ticket.ticket_id = scope + naim::RandomTokenBase64(32);
  ticket.expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(kFileTicketSeconds);
  ticket.max_chunk_bytes = kMaxChunkBytes;
  store_.InsertFileUploadTicket(ticket);
  return ServiceResult{ServiceOutcome::Ok,
                       json{{"service", "naim-controller"},
                            {"status", "issued"},
                            {"ticket_id", ticket.ticket_id},
                            {"target_node_name", ticket.target_node_name},
                            {"uploader_node_name", ticket.uploader_node_name},
                            {"target_relative_path", ticket.target_relative_path},
                            {"target_endpoint", *endpoint},
                            {"sha256", ticket.sha256},
                            {"purpose", ticket.purpose},
                            {"size_bytes", ticket.size_bytes},
                            {"if_missing", ticket.if_missing},
                            {"expires_at", ticket.expires_at},
                            {"max_chunk_bytes", ticket.max_chunk_bytes}}};
}

ServiceResult NodeTransferTickets::CheckUpload(const std::string& node_name,
                                               const json& body) const {
  const auto ticket = store_.LoadFileUploadTicket(body.value("ticket_id", std::string{}));
  if (!ticket.has_value() || ticket->target_node_name != node_name) {
    return Answer("denied", "ticket not found for this target node");
  }
  if (!IsValid(ticket->expires_at)) {
    return Answer("expired", "ticket expired");
  }
  int cache_seconds = 0;
  if (!CurrentUpload(store_, *ticket, &cache_seconds))
    return Answer("denied", "The upload assignment is no longer active.");
  store_.MarkFileUploadTicketValidated(ticket->ticket_id,
                                       ControllerTimeSupport::UtcNowSqlTimestamp());
  return ServiceResult{
      ServiceOutcome::Ok,
      json{{"service", "naim-controller"},
           {"status", "valid"},
           {"cache_seconds", cache_seconds},
           {"reuse_manifests", ticket->purpose == "batch-v1"
                                   ? TrainingStorageReuseHints(store_, db_path_, node_name)
                                   : json::array()},
           {"ticket_id", ticket->ticket_id},
           {"target_node_name", ticket->target_node_name},
           {"uploader_node_name", ticket->uploader_node_name},
           {"target_relative_path", ticket->target_relative_path},
           {"sha256", ticket->sha256},
           {"purpose", ticket->purpose},
           {"size_bytes", ticket->size_bytes},
           {"if_missing", ticket->if_missing},
           {"expires_at", ticket->expires_at},
           {"max_chunk_bytes", ticket->max_chunk_bytes}}};
}

NodeTransferTickets::SourcePaths NodeTransferTickets::ReadSourcePaths(
    const naim::RegisteredHostRecord& source, const json& requested) {
  SourcePaths result;
  std::size_t path_bytes = 0;
  for (const auto& value : requested) {
    if (!value.is_string()) {
      return {{}, "File paths must be strings."};
    }
    const auto text = value.get<std::string>();
    if (!IsNormalPath(text)) {
      return {{}, "Use normalized file paths inside storage."};
    }
    std::filesystem::path path(text);
    if (!path.is_absolute()) {
      path = std::filesystem::path(NodeStorageFiles::StorageRoot(source)) / path;
    }
    const auto resolved = path.generic_string();
    if (!NodeStorageFiles::CanSend(source, resolved) ||
        resolved.size() > kMaxPathBytes - path_bytes) {
      return {{}, "File paths must stay inside bounded storage paths."};
    }
    path_bytes += resolved.size();
    result.paths.push_back(resolved);
  }
  return result;
}

bool NodeTransferTickets::IsNormalPath(const std::string& text) {
  const std::filesystem::path path(text);
  return !text.empty() && text.find('\0') == std::string::npos &&
         text.find('\\') == std::string::npos &&
         path.lexically_normal().generic_string() == text &&
         std::none_of(path.begin(), path.end(),
                      [](const auto& part) { return part == "." || part == ".."; });
}

bool NodeTransferTickets::IsSafeRelativePath(const std::string& value) {
  const auto text = std::filesystem::path(value).lexically_normal().generic_string();
  return !text.empty() && text != "." && text.front() != '/' && text != ".." &&
         text.rfind("../", 0) != 0;
}

bool NodeTransferTickets::IsValidUpload(const naim::FileUploadTicketRecord& ticket) {
  const bool batch = ticket.purpose == "batch-v1";
  return !ticket.target_node_name.empty() && IsNormalPath(ticket.target_relative_path) &&
         !ticket.target_relative_path.ends_with('/') &&
         IsSafeRelativePath(ticket.target_relative_path) &&
         (ticket.purpose == "file" || batch) &&
         (!batch || (ticket.target_relative_path == "training/artifacts" &&
                     ticket.size_bytes <= kMaxBatchBytes)) &&
         ticket.sha256.size() == 64 &&
         std::all_of(ticket.sha256.begin(), ticket.sha256.end(),
                     [](unsigned char character) { return std::isxdigit(character); });
}

bool NodeTransferTickets::IsValid(const std::string& expires_at) {
  const auto age = ControllerTimeSupport::TimestampAgeSeconds(expires_at);
  return age.has_value() && *age < 0;
}

ServiceResult NodeTransferTickets::BadRequest(const std::string& message) {
  return ServiceResult{ServiceOutcome::InvalidRequest,
                       json{{"status", "bad_request"}, {"message", message}}};
}

ServiceResult NodeTransferTickets::Answer(const std::string& status, const std::string& message) {
  return ServiceResult{
      ServiceOutcome::Ok,
      json{{"service", "naim-controller"}, {"status", status}, {"message", message}}};
}

}  // namespace naim::controller
