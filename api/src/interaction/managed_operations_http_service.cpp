#include "naim/api/interaction/managed_operations_http_service.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <nlohmann/json.hpp>
#include <string_view>
#include <vector>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/security/operator_service_token_reader.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {
namespace {

HttpResponse Error(int status, std::string_view code) {
  HttpResponse response;
  response.status_code = status;
  response.body =
      nlohmann::json{{"error", {{"code", code}, {"retryable", status >= 500}}}}
          .dump();
  response.headers["Cache-Control"] = "no-store";
  return response;
}

bool Identifier(std::string_view value) {
  return !value.empty() && value.size() <= 96 &&
         ((value.front() >= 'a' && value.front() <= 'z') ||
          (value.front() >= '0' && value.front() <= '9')) &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) {
           return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.';
         });
}

}  // namespace

bool ManagedOperationsHttpService::IsInvocation(const HttpRequest& request) {
  constexpr std::string_view prefix = "/api/v1/planes/";
  const std::string_view path = request.path;
  if (request.method != "POST" || !path.starts_with(prefix)) return false;
  const auto plane_end = path.find('/', prefix.size());
  if (plane_end == std::string_view::npos ||
      !Identifier(path.substr(prefix.size(), plane_end - prefix.size())))
    return false;
  const auto suffix = path.substr(plane_end);
  constexpr std::string_view agents = "/agents/";
  for (const std::string_view operation : {"/invoke", "/policies/draft"})
    if (suffix.size() > agents.size() + operation.size() &&
        suffix.starts_with(agents) && suffix.ends_with(operation) &&
        Identifier(suffix.substr(
            agents.size(), suffix.size() - agents.size() - operation.size())))
      return true;
  return false;
}

std::optional<HttpResponse> ManagedOperationsHttpService::TryHandle(
    const std::string& db_path, AuthSupportService& auth,
    const HttpRequest& request) const {
  constexpr std::string_view prefix = "/api/v1/planes/";
  if (!request.path.starts_with(prefix)) return std::nullopt;
  const auto plane_end = request.path.find('/', prefix.size());
  if (plane_end == std::string::npos) return std::nullopt;
  const auto suffix = std::string_view(request.path).substr(plane_end);
  if (suffix != "/agents" && !suffix.starts_with("/agents/"))
    return std::nullopt;
  const auto plane =
      request.path.substr(prefix.size(), plane_end - prefix.size());
  if (!Identifier(plane)) return Error(400, "invalid_managed_path");
  std::string forwarded_path = request.path;
  if (!request.query_params.empty()) {
    if (request.method != "GET" || !suffix.ends_with("/storage"))
      return Error(400, "invalid_managed_query");
    for (const auto& [key, value] : request.query_params) {
      if ((key != "cursor" && key != "limit") || value.size() > 256 ||
          !std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                   (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
                   ch == '.';
          }))
        return Error(400, "invalid_managed_query");
      forwarded_path += forwarded_path == request.path ? "?" : "&";
      forwarded_path += key + "=" + value;
    }
  }
  auto required = [&]() -> std::string {
    if (suffix == "/agents") return "agents:manage";
    if (suffix.ends_with("/invoke")) return "agents:invoke";
    if (suffix.ends_with("/status")) return "agents:invoke";
    if (suffix.ends_with("/context")) return "agents:invoke";
    if (suffix.find("/storage") != std::string_view::npos)
      return "agents:invoke";
    if (suffix.find("/policies") == std::string_view::npos) return {};
    if (request.method == "GET") return "policies:read";
    if (suffix.ends_with("/publish")) return "policies:publish";
    if (suffix.ends_with("/evaluate")) return "policies:evaluate";
    return "policies:draft";
  }();
  if (required.empty()) return Error(404, "not_found");
  if (request.body.size() > 1024 * 1024) return Error(413, "request_too_large");
  const char* failure = "managed_state_unavailable";
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    failure = "managed_authentication_unavailable";
    std::string principal;
    auto service =
        auth.AuthenticatePlaneServiceAccount(store, naim::controller::AuthRequestCredentials::From(request), plane, required);
    if (!service.has_value() && required == "agents:manage")
      service =
          auth.AuthenticateControllerServiceAccount(store, naim::controller::AuthRequestCredentials::From(request), required);
    if (!service.has_value() &&
        (suffix.find("/storage") != std::string_view::npos ||
         suffix.ends_with("/context"))) {
      required =
          suffix.ends_with("/context") ? "policies:read" : "policies:evaluate";
      service =
          auth.AuthenticatePlaneServiceAccount(store, naim::controller::AuthRequestCredentials::From(request), plane, required);
    }
    if (service.has_value()) {
      const auto account =
          store.LoadServiceAccountById(service->second.principal_id);
      if (!account.has_value() ||
          (!account->plane_name.empty() && account->plane_name != plane))
        return Error(403, "managed_plane_forbidden");
      principal = service->second.principal_id;
    } else if (const auto user =
                   auth.RequireControllerAdminUser(store, naim::controller::AuthRequestCredentials::From(request))) {
      principal = "user:" + std::to_string(user->id);
    } else {
      return Error(401, "managed_authentication_required");
    }
    failure = "managed_plane_state_invalid";
    const auto desired = store.LoadDesiredState(plane);
    if (!desired.has_value()) return Error(404, "plane_not_found");
    if (!desired->protected_plane)
      return Error(409, "protected_managed_plane_required");
    const char* endpoint = std::getenv("NAIM_MANAGED_OPERATIONS_URL");
    const char* token_file = std::getenv("NAIM_MANAGED_OPERATIONS_TOKEN_FILE");
    if (!endpoint || !*endpoint || !token_file || !*token_file)
      return Error(503, "managed_operations_not_configured");
    failure = "managed_proxy_key_unavailable";
    const auto token =
        naim::security::OperatorServiceTokenReader{}.Read(token_file);
    failure = "managed_endpoint_invalid";
    const auto target = ParseControllerEndpointTarget(endpoint);
    failure = "managed_operations_unavailable";
    auto response = SendControllerHttpRequest(
        target, request.method, forwarded_path, request.body,
        {{"Authorization", "Bearer " + token},
         {"Content-Type", "application/json"},
         {"x-naim-managed-principal", principal},
         {"x-naim-managed-authority", required}},
        185000,
        ControllerHttpBufferPolicy{IsInvocation(request), 4 * 1024 * 1024});
    if (response.status_code < 200 || response.status_code >= 600 ||
        (response.status_code >= 300 && response.status_code < 400))
      return Error(502, "invalid_managed_response");
    if (!response.content_type.starts_with("application/json") &&
        !response.content_type.starts_with("text/event-stream"))
      return Error(502, "invalid_managed_content_type");
    // The internal runtime cannot set cookies or redirect a public client.
    response.headers.clear();
    response.headers["Cache-Control"] = "no-store";
    return response;
  } catch (const std::exception& error) {
    // Do not copy target, credentials, policy text or upstream response bytes
    // to the response. The log has the cause only for a connection problem.
    std::cerr << "managed operations request failed: plane=" << plane
              << " code=" << failure;
    if (std::string_view(failure) == "managed_operations_unavailable")
      std::cerr << " error=" << std::string_view(error.what()).substr(0, 300);
    std::cerr << std::endl;
    return Error(503, failure);
  }
}

}  // namespace naim::controller
