#include "naim/api/notifications/email_http.h"
#include "naim/api/auth/auth_request_credentials.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/notifications/email_service.h"
#include "naim/http/http_message_support.h"
#include <cstdlib>
namespace naim::controller {
std::optional<HttpResponse> HandleEmailRequest(const std::string &db_path,
                                               AuthSupportService &auth,
                                               const HttpRequest &request) {
  const std::string root = "/api/v1/me/notifications/email";
  if (request.path != root && !request.path.starts_with(root + "/"))
    return std::nullopt;
  const auto response = [](int status, const nlohmann::json &body) {
    return naim::controller::HttpMessageSupport::BuildJsonResponse(
        status, body, {{"Cache-Control", "no-store"}});
  };
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto session = auth.AuthenticateControllerUserSession(store, naim::controller::AuthRequestCredentials::From(request));
  if (!session)
    return response(401, {{"status", "unauthorized"}});
  if (session->second.session_kind != "web" || session->first.id <= 0)
    return response(403, {{"status", "personal_session_required"}});
  if (request.method != "GET" && request.method != "HEAD") {
    const auto origin = request.headers.find("origin");
    const char *configured_origin = std::getenv("NAIM_WEBAUTHN_ORIGIN");
    const auto host = request.headers.find("host");
    const std::string expected =
        configured_origin && *configured_origin
            ? configured_origin
            : (host != request.headers.end() ? "https://" + host->second : "");
    if (origin != request.headers.end() && origin->second != expected)
      return response(403, {{"status", "origin_forbidden"}});
    const auto content = request.headers.find("content-type");
    if (content == request.headers.end() ||
        !content->second.starts_with("application/json"))
      return response(415, {{"status", "json_required"}});
  }
  try {
    EmailService email(db_path);
    const int owner = session->first.id;
    if (request.method == "GET" && request.path == root)
      return response(200, email.Settings(owner));
    if (request.method == "GET" && request.path == root + "/catalog")
      return response(200, email.Catalog());
    if (request.method == "GET" && request.path == root + "/deliveries")
      return response(200, email.Deliveries(owner));
    if (request.method == "PUT" && request.path == root)
      return response(
          200, email.Configure(owner, nlohmann::json::parse(request.body)));
    if (request.method == "POST" && request.path == root + "/test")
      return response(202, email.Test(owner));
    return response(405, {{"status", "method_not_allowed"}});
  } catch (const std::invalid_argument &error) {
    return response(400, {{"status", error.what()}});
  } catch (const nlohmann::json::exception &) {
    return response(400, {{"status", "email_settings_invalid"}});
  } catch (const std::exception &) {
    return response(503, {{"status", "email_service_unavailable"}});
  }
}
} // namespace naim::controller
