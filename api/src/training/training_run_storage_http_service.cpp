#include "naim/api/training/training_run_storage_http_service.h"

#include <exception>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/training/training_http_access.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

std::optional<HttpResponse> TrainingRunStorageHttpService::TryHandle(
    const std::string& db_path,
    const RoutedRequest& request) const {
  // These operations have no body.
  static const RouteActions<Operation> plain{
      {"training.storage.nodes",
       [](const TrainingRunStorageService& storage, const AuthCredentials& caller,
          const std::string& run_id, const nlohmann::json&) {
         return storage.Nodes(caller, run_id);
       }},
      {"training.storage.retention",
       [](const TrainingRunStorageService& storage, const AuthCredentials& caller,
          const std::string& run_id, const nlohmann::json&) {
         return storage.Retention(caller, run_id);
       }},
      {"training.storage.plan",
       [](const TrainingRunStorageService& storage, const AuthCredentials& caller,
          const std::string& run_id, const nlohmann::json&) {
         return storage.Plan(caller, run_id);
       }},
  };
  static const RouteActions<Operation> with_body{
      {"training.storage.inspect",
       [](const TrainingRunStorageService& storage, const AuthCredentials& caller,
          const std::string& run_id, const nlohmann::json& body) {
         return storage.Inspect(caller, run_id, body);
       }},
      {"training.storage.release",
       [](const TrainingRunStorageService& storage, const AuthCredentials& caller,
          const std::string& run_id, const nlohmann::json& body) {
         return storage.Release(caller, run_id, body);
       }},
      {"training.storage.execute",
       [](const TrainingRunStorageService& storage, const AuthCredentials& caller,
          const std::string& run_id, const nlohmann::json& body) {
         return storage.Execute(caller, run_id, body);
       }},
      {"training.storage.cancel",
       [](const TrainingRunStorageService& storage, const AuthCredentials& caller,
          const std::string& run_id, const nlohmann::json& body) {
         return storage.Cancel(caller, run_id, body);
       }},
      {"training.storage.status",
       [](const TrainingRunStorageService& storage, const AuthCredentials& caller,
          const std::string& run_id, const nlohmann::json& body) {
         return storage.Status(caller, run_id, body);
       }},
      {"training.cleanup.plan",
       [](const TrainingRunStorageService& storage, const AuthCredentials& caller,
          const std::string& run_id, const nlohmann::json& body) {
         return storage.CleanupPlan(caller, run_id, body);
       }},
      {"training.cleanup.execute",
       [](const TrainingRunStorageService& storage, const AuthCredentials& caller,
          const std::string& run_id, const nlohmann::json& body) {
         return storage.CleanupExecute(caller, run_id, body);
       }},
      {"training.cleanup.status",
       [](const TrainingRunStorageService& storage, const AuthCredentials& caller,
          const std::string& run_id, const nlohmann::json& body) {
         return storage.CleanupStatus(caller, run_id, body);
       }},
  };
  static const RouteList<bool> cleanup{
      {"training.cleanup.plan", true},
      {"training.cleanup.execute", true},
      {"training.cleanup.status", true},
  };
  static const RouteList<bool> session_only{
      {"training.storage.inspect", true},
      {"training.storage.release", true},
  };
  if (!plain.HasPath(request) && !with_body.HasPath(request)) {
    return std::nullopt;
  }
  const HttpRequest& http = request.http();
  const auto& run_id = request.Argument("id");
  const TrainingRunStorageService storage(db_path, settings_);
  const auto caller = AuthRequestCredentials::From(http);
  if (const auto* operation = plain.Find(request)) {
    return TrainingHttpReply::Of((*operation)(storage, caller, run_id, {}));
  }
  const auto* operation = with_body.Find(request);
  if (operation == nullptr) {
    return Reject(storage, http, run_id, 405,
                  cleanup.HasPath(request) ? "Use cleanup plan, execute or status."
                                           : "Use storage status, plan or execute.");
  }
  nlohmann::json body;
  try {
    body = HttpMessageSupport::ParseJsonBody(http);
  } catch (const std::exception& error) {
    if (http.mcp_identity && session_only.Find(request) != nullptr) {
      // The operation refuses an MCP key before it reads the body.
      return TrainingHttpReply::Of(storage.Inspect(caller, run_id, nlohmann::json::object()));
    }
    return Reject(storage, http, run_id, 422, error.what());
  }
  return TrainingHttpReply::Of((*operation)(storage, caller, run_id, body));
}

HttpResponse TrainingRunStorageHttpService::Reject(const TrainingRunStorageService& storage,
                                                   const HttpRequest& request,
                                                   const std::string& run_id,
                                                   int status_code,
                                                   const std::string& message) {
  const bool change = TrainingHttpAccess::Need(request) != TrainingAccess::Need::Read;
  if (const auto denied =
          storage.CheckAccess(AuthRequestCredentials::From(request), run_id, change)) {
    return TrainingHttpReply::Of(*denied);
  }
  return TrainingHttpReply::Message(status_code, message);
}

}  // namespace naim::controller
