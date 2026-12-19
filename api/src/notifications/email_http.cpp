#include "naim/api/notifications/email_http.h"
#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/notifications/email_service.h"
#include "naim/http/http_message_support.h"
namespace naim::controller {
std::optional<HttpResponse> HandleEmailRequest(const std::string &db_path,
                                               AuthSupportService &auth,
                                               const ControlNodeSettings &settings,
                                               const RoutedRequest &routed) {
  using Json = nlohmann::json;
  using Action = std::pair<int, Json> (*)(EmailService &email, int owner, const std::string &body);
  static const RouteActions<Action> actions{
      {"notifications.email.read",
       [](EmailService &email, int owner, const std::string &) {
         return std::pair<int, Json>(200, email.Settings(owner));
       }},
      {"notifications.email.catalog",
       [](EmailService &email, int, const std::string &) {
         return std::pair<int, Json>(200, email.Catalog());
       }},
      {"notifications.email.deliveries",
       [](EmailService &email, int owner, const std::string &) {
         return std::pair<int, Json>(200, email.Deliveries(owner));
       }},
      {"notifications.email.update",
       [](EmailService &email, int owner, const std::string &body) {
         return std::pair<int, Json>(200, email.Configure(owner, Json::parse(body)));
       }},
      {"notifications.email.test",
       [](EmailService &email, int owner, const std::string &) {
         return std::pair<int, Json>(202, email.Test(owner));
       }},
  };
  if (!actions.HasPath(routed))
    return std::nullopt;
  const HttpRequest &request = routed.http();
  const auto response = [](int status, const nlohmann::json &body) {
    return naim::controller::HttpMessageSupport::BuildJsonResponse(
        status, body, {{"Cache-Control", "no-store"}});
  };
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto session = auth.AuthenticateControllerUserSession(store, naim::controller::AuthRequestCredentials::From(request));
  if (!session)
    return response(401, {{"status", "unauthorized"}});
  // An MCP key reads the settings and the sent messages of its owner.
  const bool key_reads = session->second.session_kind == "mcp" && request.method == "GET";
  if ((!session->second.IsPersonal() && !key_reads) || session->first.id <= 0)
    return response(403, {{"status", "personal_session_required"}});
  if (request.method != "GET" && request.method != "HEAD") {
    const auto origin = request.headers.find("origin");
    const auto host = request.headers.find("host");
    const std::string expected =
        !settings.sign_in.origin.empty()
            ? settings.sign_in.origin
            : (host != request.headers.end() ? "https://" + host->second : "");
    if (origin != request.headers.end() && origin->second != expected)
      return response(403, {{"status", "origin_forbidden"}});
    const auto content = request.headers.find("content-type");
    if (content == request.headers.end() ||
        !content->second.starts_with("application/json"))
      return response(415, {{"status", "json_required"}});
  }
  try {
    EmailService email(db_path, settings.control.mail, settings.control.links);
    if (const auto *action = actions.Find(routed)) {
      const auto [status, body] = (*action)(email, session->first.id, request.body);
      return response(status, body);
    }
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
