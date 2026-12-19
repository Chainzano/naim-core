#include "naim/runtime/knowledge/knowledge_server.h"
#include "naim/runtime/knowledge/client_sync_plane_write_guard.h"

#include "naim/knowledge/client_sync_access_codec.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>

#include "naim/http/controller_http_server_support.h"
#include "naim/http/controller_network_manager.h"
#include "naim/runtime/knowledge/knowledge_server_signal_handler.h"
#include "naim/security/operator_service_token_reader.h"

namespace naim::knowledge_runtime {

KnowledgeServer::ApiError::ApiError(int status, std::string code, std::string message)
    : std::runtime_error(std::move(message)), status_(status), code_(std::move(code)) {}

KnowledgeServer::KnowledgeServer(KnowledgeRuntimeConfig config)
    : config_(std::move(config)),
      store_(config_.store_path, config_.protected_plane, config_.read_only,
             config_.index_links_path),
      service_token_(naim::security::OperatorServiceTokenReader{}.Read(
          config_.service_token_file)) {}

KnowledgeServer::~KnowledgeServer() {
  RequestStop();
}

int KnowledgeServer::Run() {
  if (!config_.read_only) {
    std::filesystem::create_directories(config_.store_path);
  }
  std::filesystem::create_directories(config_.status_path.parent_path());
  SetReadyFile(false);
  store_.Open();
  WriteRuntimeStatus("starting", false);

  KnowledgeServerSignalHandler::Install(stop_requested_);

  listen_fd_ = naim::controller::ControllerNetworkManager::CreateListenSocket(
      config_.listen_host,
      config_.port);
  WriteRuntimeStatus("running", true);
  SetReadyFile(true);

  try {
    AcceptLoop();
  } catch (...) {
    WriteRuntimeStatus("stopped", false);
    SetReadyFile(false);
    naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(listen_fd_);
    listen_fd_ = naim::platform::kInvalidSocket;
    throw;
  }

  WriteRuntimeStatus("stopped", false);
  SetReadyFile(false);
  naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(listen_fd_);
  listen_fd_ = naim::platform::kInvalidSocket;
  return 0;
}

void KnowledgeServer::RequestStop() {
  const bool was_requested = stop_requested_.exchange(true);
  if (!was_requested && naim::platform::IsSocketValid(listen_fd_)) {
    WriteRuntimeStatus("stopping", false);
    SetReadyFile(false);
    naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(listen_fd_);
  }
}

void KnowledgeServer::AcceptLoop() {
  while (!stop_requested_.load()) {
    naim::platform::PollFd fd_state{};
    fd_state.fd = listen_fd_;
    fd_state.events = POLLIN;
    const int poll_result = naim::platform::Poll(&fd_state, 1, 250);
    if (poll_result < 0) {
      if (stop_requested_.load() || naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      throw std::runtime_error(
          "poll failed: " + naim::controller::ControllerNetworkManager::SocketErrorMessage());
    }
    if (poll_result == 0 || (fd_state.revents & POLLIN) == 0) {
      continue;
    }

    const auto client_fd = accept(listen_fd_, nullptr, nullptr);
    if (!naim::platform::IsSocketValid(client_fd)) {
      if (stop_requested_.load() || naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      throw std::runtime_error(
          "accept failed: " + naim::controller::ControllerNetworkManager::SocketErrorMessage());
    }
    if (!connection_limiter_.TryAcquire()) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd,
          BuildJsonResponse(
              503,
              nlohmann::json{{"error", "connection_limit_reached"},
                             {"message", "too many concurrent connections"}}));
      naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(
          client_fd);
      continue;
    }
    std::thread([this, client_fd]() {
      naim::core::ActiveConnectionScope connection_scope(&connection_limiter_);
      HandleClient(client_fd);
    }).detach();
  }
}

void KnowledgeServer::HandleClient(naim::platform::SocketHandle client_fd) {
  const auto read_result = naim::core::ReadBoundedHttpRequest(
      client_fd, naim::core::BoundedHttpReadLimits{},
      [](const std::string &request_data) {
        return naim::controller::ControllerHttpServerSupport::
            ExpectedRequestBytes(request_data);
      },
      [](const naim::platform::SocketHandle socket,
         const std::string &request_data) {
        return !naim::controller::ControllerHttpServerSupport::
                   Expects100Continue(request_data) ||
               naim::controller::ControllerNetworkManager::SendAll(
                   socket, "HTTP/1.1 100 Continue\r\n\r\n");
      });

  if (read_result.status == naim::core::BoundedHttpReadStatus::complete) {
    try {
      const HttpRequest request =
          naim::controller::ControllerHttpServerSupport::ParseHttpRequest(
              read_result.request_data);
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd,
          HandleRequest(request));
    } catch (const ApiError& error) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd,
          BuildJsonResponse(
              error.status(),
              nlohmann::json{{"error", error.code()}, {"message", error.what()}}));
    } catch (const naim::knowledge::ClientSyncAccessDenied&) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd, BuildJsonResponse(403, {{"error", "client_sync_access_denied"}}));
    } catch (const std::invalid_argument&) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd, BuildJsonResponse(400, {{"error", "invalid_client_sync_request"}}));
    } catch (const std::exception& error) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd,
          BuildJsonResponse(
              500,
              nlohmann::json{{"error", "internal_error"}, {"message", error.what()}}));
    }
  } else {
    const int status_code =
        naim::core::BoundedHttpReadStatusCode(read_result.status);
    if (status_code != 0) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd,
          BuildJsonResponse(status_code,
                            nlohmann::json{{"error", "invalid_http_request"},
                                           {"message", read_result.message}}));
    }
  }
  naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
}

HttpResponse KnowledgeServer::HandleRequest(const HttpRequest& request) {
  if (!(request.method == "GET" && request.path == "/health")) {
    const auto token = request.headers.find("x-naim-knowledge-service-token");
    if (token == request.headers.end() ||
        !naim::security::OperatorServiceTokenReader{}.Matches(token->second, service_token_)) {
      throw ApiError(401, "runtime_service_auth_required", "Runtime service authentication is required");
    }
  }
  if (config_.read_only && request.method != "GET") {
    const auto parts = SplitPath(request.path);
    const bool query = request.method == "POST" && parts.size() == 2 &&
                       parts[0] == "v1" &&
                       (parts[1] == "search" || parts[1] == "context" ||
                        parts[1] == "query-route" || parts[1] == "catalog" ||
                        parts[1] == "markdown-export" ||
                        parts[1] == "graph-neighborhood" || parts[1] == "graph-overview" || parts[1] == "graph-activity" ||
                        parts[1] == "structure-scan");
    const bool export_query = request.method == "POST" && parts.size() == 3 &&
                              parts[0] == "v1" && parts[1] == "client-sync" &&
                              parts[2] == "export";
    if (!query && !export_query) {
      throw ApiError(403, "read_only_archive", "knowledge archive rejects mutations");
    }
  }
  if (request.method == "GET") {
    return HandleGet(request);
  }
  if (request.method == "POST") {
    return HandlePost(request);
  }
  if (request.method == "PUT") {
    return HandlePut(request);
  }
  if (request.method == "DELETE") {
    return HandleDelete(request);
  }
  throw ApiError(405, "method_not_allowed", "method not allowed");
}

HttpResponse KnowledgeServer::HandleGet(const HttpRequest& request) {
  const auto parts = SplitPath(request.path);
  if (parts.size() == 1 && parts[0] == "health") {
    return BuildJsonResponse(200, nlohmann::json{{"ok", true}, {"ready", true}});
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "status") {
    naim::knowledge::KnowledgeSequence checkpoint = 0;
    if (const auto selected = request.query_params.find("checkpoint_sequence");
        selected != request.query_params.end()) {
      try {
        checkpoint = std::stoll(selected->second);
      } catch (...) {
        throw ApiError(400, "invalid_checkpoint_sequence",
                       "checkpoint_sequence must be an integer");
      }
      if (checkpoint < 0)
        throw ApiError(400, "invalid_checkpoint_sequence",
                       "checkpoint_sequence must be non-negative");
    }
    return BuildJsonResponse(200, store_.Status(config_.service_id, checkpoint));
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "blocks") {
    auto result = store_.ReadBlock(parts[2], AdmittedScopes(request));
    if (!result.contains("error") && !config_.read_only) {
      result = store_.ReadBlockForUsing(parts[2]);
    }
    if (result.contains("error")) {
      throw ApiError(404, result.value("error", "not_found"), result.value("message", "not found"));
    }
    return BuildJsonResponse(200, result);
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "heads") {
    return BuildJsonResponse(200, store_.ResolveHead(parts[2], AdmittedScopes(request)));
  }
  if (parts.size() == 4 && parts[0] == "v1" && parts[1] == "blocks" &&
      parts[3] == "neighbors") {
    auto access = KnowledgeStore::AdmittedAccess(AdmittedScopes(request));
    // A plane reader (the office reflection) sees only the relations whose
    // both blocks are visible to the plane.
    if (const auto plane = request.query_params.find("plane_id");
        plane != request.query_params.end() && !plane->second.empty()) {
      access["plane_id"] = plane->second;
      if (const auto selected = request.query_params.find("selected_knowledge_ids");
          selected != request.query_params.end()) {
        const auto ids = nlohmann::json::parse(selected->second, nullptr, false);
        if (!ids.is_array()) throw ApiError(400, "invalid_request", "selected_knowledge_ids");
        access["selected_knowledge_ids"] = ids;
      }
    }
    return BuildJsonResponse(200, store_.Neighbors(parts[2], access));
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "capsules") {
    const auto result = store_.ReadCapsule(parts[2]);
    if (result.contains("error")) {
      throw ApiError(404, result.value("error", "not_found"), result.value("message", "not found"));
    }
    return BuildJsonResponse(200, result);
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "reviews") {
    return BuildJsonResponse(
        200,
        store_.ListReviewItems(nlohmann::json{
            {"status", request.query_params.count("status") == 0
                           ? std::string("pending")
                           : request.query_params.at("status")}}));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "catalog") {
    return BuildJsonResponse(
        200,
        store_.CatalogQuery(nlohmann::json{
            {"term", request.query_params.count("term") == 0 ? std::string{} : request.query_params.at("term")}}));
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "replica-merges" &&
      parts[2] == "status") {
    const auto it = request.query_params.find("plane_id");
    return BuildJsonResponse(
        200,
        store_.ReplicaMergeStatus(it == request.query_params.end() ? "" : it->second));
  }
  throw ApiError(404, "not_found", "route not found");
}

HttpResponse KnowledgeServer::HandlePost(const HttpRequest& request) {
  const auto parts = SplitPath(request.path);
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "blocks") {
    auto result = store_.WriteBlock(ParseJsonBody(request));
    ThrowOnError(result);
    return BuildJsonResponse(result.value("status", std::string{}) == "version_conflict" ? 409 : 201,
                             result);
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "blocks" &&
      parts[2] == "purge-batch") {
    const auto result = store_.PurgeBlocks(ParseJsonBody(request));
    ThrowOnError(result);
    return BuildJsonResponse(200, result);
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "blocks" &&
      parts[2] == "purge-prefix") {
    return BuildJsonResponse(200, store_.PurgeBlocksByPrefix(ParseJsonBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "log-segments") {
    return BuildJsonResponse(202, store_.WriteLogSegments(ParseJsonBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "relations") {
    const auto result = store_.WriteRelation(ParseJsonBody(request));
    ThrowOnError(result);
    return BuildJsonResponse(201, result);
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "search") {
    return BuildJsonResponse(200, store_.Search(ParseReadBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "context") {
    return BuildJsonResponse(200, store_.Context(ParseReadBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "query-route") {
    return BuildJsonResponse(200, store_.QueryRoute(ParseReadBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "source-ingest") {
    return BuildJsonResponse(200, store_.IngestSource(ParseJsonBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "capsules") {
    return BuildJsonResponse(201, store_.BuildCapsule(ParseJsonBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "overlays") {
    return BuildJsonResponse(201, store_.WriteOverlay(ParseJsonBody(request)));
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "replica-merges" &&
      parts[2] == "schedule") {
    return BuildJsonResponse(200, store_.ScheduleReplicaMerge(ParseJsonBody(request)));
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "replica-merges" &&
      parts[2] == "run-due") {
    return BuildJsonResponse(200, store_.RunScheduledReplicaMerges(ParseJsonBody(request)));
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "replica-merges" &&
      parts[2] == "reconcile-daily") {
    return BuildJsonResponse(200, store_.ReconcileDailyReplicaSchedules(ParseJsonBody(request)));
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "replica-merges" &&
      parts[2] == "trigger") {
    return BuildJsonResponse(200, store_.TriggerReplicaMerge(ParseJsonBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "repair") {
    return BuildJsonResponse(200, store_.RunRepair(ParseJsonBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "cleanup") {
    return BuildJsonResponse(200, store_.Cleanup(ParseJsonBody(request)));
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "storage" &&
      parts[2] == "compact") {
    const auto payload = ParseJsonBody(request);
    if (!payload.value("confirm", false)) {
      throw ApiError(400, "confirmation_required",
                     "storage compaction requires confirm=true");
    }
    return BuildJsonResponse(200, store_.CompactStorage(payload.value("force", false)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "markdown-export") {
    return BuildJsonResponse(200, store_.MarkdownExport(ParseReadBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "markdown-import") {
    return BuildJsonResponse(200, store_.MarkdownImport(ParseJsonBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "graph-activity") {
    return BuildJsonResponse(200, store_.GraphActivity(ParseReadBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "retrieval-context-included") {
    const auto payload = ParseJsonBody(request);
    if (!payload.contains("_retrieval_trace")) throw ApiError(403, "trusted_trace_required", "An admitted retrieval trace is required");
    return BuildJsonResponse(200, store_.RecordContextIncluded(payload));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "structure-scan") {
    return BuildJsonResponse(200, store_.StructureScan(ParseReadBody(request)));
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "graph-overview") {
    const auto result = store_.GraphOverview(ParseReadBody(request));
    return BuildJsonResponse(result.value("status", "") == "snapshot_changed" ? 409 : 200, result);
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "graph-neighborhood") {
    const auto result = store_.GraphNeighborhood(ParseReadBody(request));
    return BuildJsonResponse(result.value("status", "") == "snapshot_changed" ? 409 : 200, result);
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "client-sync" &&
      (parts[2] == "export" || parts[2] == "push")) {
    const auto context = request.headers.find("x-naim-knowledge-client-sync-access");
    const auto mode = request.headers.find("x-naim-knowledge-client-sync-mode");
    const bool exporting = parts[2] == "export";
    if (mode == request.headers.end()) {
      throw ApiError(403, "client_sync_authority_required", "Explicit client sync authority is required");
    }
    if (mode->second == "operator" && context == request.headers.end()) {
      const auto payload = exporting ? ParseReadBody(request) : ParseJsonBody(request);
      return BuildJsonResponse(200, exporting ? store_.ClientSyncExport(payload)
                                              : store_.ClientSyncPush(payload));
    }
    if (mode->second != "subject" || context == request.headers.end()) {
      throw ApiError(403, "client_sync_authority_required", "Invalid client sync authority");
    }
    try {
      const auto access = naim::knowledge::ClientSyncAccessCodec{}.FromAuthenticatedJson(
          nlohmann::json::parse(context->second));
      const auto payload = ParseJsonBody(request);
      return BuildJsonResponse(200, exporting ? store_.ClientSyncExport(payload, access)
                                              : store_.ClientSyncPush(payload, access));
    } catch (const nlohmann::json::exception&) {
      throw ApiError(400, "invalid_client_sync_context", "Invalid runtime client sync context");
    }
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "catalog") {
    return BuildJsonResponse(200, store_.CatalogUpsert(ParseJsonBody(request)));
  }

  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "recalcUsageIdeces") {
    return BuildJsonResponse(200, store_.RecalculationUsageIndexs());
  }

  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "cleanUnusageData") {
    return BuildJsonResponse(200, store_.CleanUnusageData(ParseJsonBody(request)));
  }

  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "setExtraWeightByType") {
    return BuildJsonResponse(200, store_.SetExtraWeightByType(ParseJsonBody(request)));
  }

  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "setRecomendetStorageSize") {
    return BuildJsonResponse(200, store_.SetRecomendetStorageSize(ParseJsonBody(request)));
  }

  throw ApiError(404, "not_found", "route not found");
}

HttpResponse KnowledgeServer::HandlePut(const HttpRequest& request) {
  const auto parts = SplitPath(request.path);
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "heads") {
    const auto result = store_.UpdateHead(parts[2], ParseJsonBody(request));
    ThrowOnError(result);
    return BuildJsonResponse(200, result);
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "reviews") {
    const auto result = store_.DecideReviewItem(parts[2], ParseJsonBody(request));
    ThrowOnError(result);
    return BuildJsonResponse(200, result);
  }
  throw ApiError(404, "not_found", "route not found");
}

HttpResponse KnowledgeServer::HandleDelete(const HttpRequest& request) {
  const auto parts = SplitPath(request.path);
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "blocks") {
    const auto result = store_.DeleteBlock(parts[2], ParseJsonBody(request));
    ThrowOnError(result);
    return BuildJsonResponse(200, result);
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "relations") {
    const auto result = store_.DeleteRelation(parts[2], ParseJsonBody(request));
    ThrowOnError(result);
    return BuildJsonResponse(200, result);
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "sources") {
    const auto result = store_.DeleteSource(parts[2], ParseJsonBody(request));
    ThrowOnError(result);
    return BuildJsonResponse(200, result);
  }
  throw ApiError(404, "not_found", "route not found");
}

void KnowledgeServer::ThrowOnError(const nlohmann::json& result) {
  if (!result.contains("error")) {
    return;
  }
  const auto code = result.value("error", std::string("not_found"));
  throw ApiError(code == ClientSyncPlaneWriteGuard::kRefused ? 403 : 404, code,
                 result.value("message", "not found"));
}

std::vector<std::string> KnowledgeServer::SplitPath(const std::string& path) const {
  std::vector<std::string> parts;
  std::string current;
  for (char ch : path) {
    if (ch == '/') {
      if (!current.empty()) {
        parts.push_back(current);
        current.clear();
      }
      continue;
    }
    current.push_back(ch);
  }
  if (!current.empty()) {
    parts.push_back(current);
  }
  return parts;
}

std::vector<std::string> KnowledgeServer::AdmittedScopes(const HttpRequest& request) {
  const auto header = request.headers.find(std::string(naim::knowledge::kProtectedScopesHeader));
  if (header == request.headers.end()) return {};
  const auto parsed = nlohmann::json::parse(header->second, nullptr, false);
  if (!parsed.is_array() || parsed.size() > 16 ||
      std::any_of(parsed.begin(), parsed.end(), [](const nlohmann::json& scope) {
        return !scope.is_string() ||
               !naim::knowledge::IsProtectedKnowledgeScope(scope.get_ref<const std::string&>());
      })) {
    throw ApiError(400, "invalid_protected_scopes", "Invalid admitted protected scopes");
  }
  return parsed.get<std::vector<std::string>>();
}

nlohmann::json KnowledgeServer::ParseReadBody(const HttpRequest& request) {
  auto payload = ParseJsonBody(request);
  KnowledgeStore::RestrictProtectedScopes(payload);
  return payload;
}

nlohmann::json KnowledgeServer::ParseJsonBody(const HttpRequest& request) {
  auto payload = request.body.empty() ? nlohmann::json::object() : nlohmann::json::parse(request.body, nullptr, false);
  if (!payload.is_object()) throw ApiError(400, "invalid_json", "request body must be a JSON object");
  payload.erase("_retrieval_trace");
  // Only the controller header admits protected scopes.
  payload.erase(KnowledgeStore::kAdmittedScopesField);
  if (const auto admitted = AdmittedScopes(request); !admitted.empty()) {
    payload[KnowledgeStore::kAdmittedScopesField] = admitted;
  }
  const auto trace = request.headers.find("x-naim-knowledge-retrieval-trace");
  if (trace != request.headers.end()) {
    const auto parsed = nlohmann::json::parse(trace->second, nullptr, false);
    if (!parsed.is_object() || parsed.value("origin", "") != "model_retrieval")
      throw ApiError(400, "invalid_retrieval_trace", "Invalid internal retrieval trace");
    payload["_retrieval_trace"] = parsed;
  }
  return payload;
}

HttpResponse KnowledgeServer::BuildJsonResponse(
    int status_code,
    const nlohmann::json& payload) const {
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.body = payload.dump();
  response.headers["Cache-Control"] = "no-store";
  return response;
}

void KnowledgeServer::WriteRuntimeStatus(const std::string& phase, bool ready) const {
  nlohmann::json status = store_.Status(config_.service_id);
  status["runtime_phase"] = phase;
  status["ready"] = ready;
  status["node_name"] = config_.node_name;
  status["listen_host"] = config_.listen_host;
  status["port"] = config_.port;
  status["read_only"] = config_.read_only;
  std::ofstream output(config_.status_path);
  output << status.dump(2) << "\n";
}

void KnowledgeServer::SetReadyFile(bool ready) const {
  std::error_code error;
  if (ready) {
    std::ofstream output(config_.ready_path);
    output << "ready\n";
  } else {
    std::filesystem::remove(config_.ready_path, error);
  }
}

}  // namespace naim::knowledge_runtime
