#include "naim/control/host/node_transfer_tickets.h"

#include <algorithm>
#include <cctype>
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

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr std::uintmax_t kMaxChunkBytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxPathBytes = 64U * 1024U;
constexpr std::uintmax_t kMaxBatchBytes = 8 * 1024 * 1024;
constexpr int kFileTicketSeconds = 7200;
// One image goes in one stream; a slow LAN sends 10 GB in less than 30 minutes.
constexpr int kImageTicketSeconds = 1800;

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
  const auto endpoint = NodePeerLinks(store_).DirectEndpoint(requester, source_name);
  if (!endpoint.has_value()) {
    return Answer("not_available", "source node is not directly reachable over LAN");
  }
  naim::FileTransferTicketRecord ticket;
  ticket.ticket_id = naim::RandomTokenBase64(32);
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
      source->session_state != "connected" || !naim::PeerImagePolicy::IsTransferable(image)) {
    return BadRequest("Select a NAIM release image on another connected host.");
  }
  const auto endpoint = NodePeerLinks(store_).DirectEndpoint(node_name, source_name);
  if (!endpoint.has_value()) {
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
  store_.MarkFileTransferTicketValidated(ticket->ticket_id,
                                         ControllerTimeSupport::UtcNowSqlTimestamp());
  json source_paths = json::parse(ticket->source_paths_json, nullptr, false);
  if (!source_paths.is_array()) {
    source_paths = json::array();
  }
  const auto& fingerprint = ticket->requester_controller_fingerprint;
  return ServiceResult{ServiceOutcome::Ok,
                       json{{"service", "naim-controller"},
                            {"status", "valid"},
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
  ticket.target_relative_path =
      std::filesystem::path(body.value("target_relative_path", std::string{}))
          .lexically_normal()
          .generic_string();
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
  const auto endpoint =
      NodePeerLinks(store_).DirectEndpoint(ticket.uploader_node_name, ticket.target_node_name);
  if (!endpoint.has_value()) {
    return Answer("not_available", "target node is not directly reachable over LAN");
  }
  ticket.ticket_id = naim::RandomTokenBase64(32);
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
  store_.MarkFileUploadTicketValidated(ticket->ticket_id,
                                       ControllerTimeSupport::UtcNowSqlTimestamp());
  return ServiceResult{
      ServiceOutcome::Ok,
      json{{"service", "naim-controller"},
           {"status", "valid"},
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
  return !ticket.target_node_name.empty() && IsSafeRelativePath(ticket.target_relative_path) &&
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
