#include "naim/api/auth/cli_session_http_service.h"

#include "naim/api/http/route_actions.h"
#include "naim/control/auth/cli_sessions.h"
#include "naim/control/infra/service_outcome_code.h"
#include "naim/http/http_request_reader.h"

namespace naim::controller {

using nlohmann::json;

CliSessionHttpService::CliSessionHttpService(const AuthHttpSupport& support) : support_(support) {}

std::optional<HttpResponse> CliSessionHttpService::HandleRequest(
    const std::string& db_path, const RoutedRequest& routed) const {
  static const naim::controller::RouteActions<Action> actions{
      {"sign-in.cli.challenge", &CliSessionHttpService::Challenge},
      {"sign-in.cli.verify", &CliSessionHttpService::Verify},
  };
  if (!actions.HasPath(routed)) {
    return std::nullopt;
  }
  const auto* action = actions.Find(routed);
  if (action == nullptr) {
    return Refuse(405, "method_not_allowed", "the route does not have this method");
  }
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    return (this->**action)(store, routed.http());
  } catch (const json::exception&) {
    return Refuse(400, "bad_request", "the body is not a JSON object with text fields");
  } catch (const std::exception& error) {
    return Refuse(500, "internal_error", error.what());
  }
}

std::optional<HttpResponse> CliSessionHttpService::Restrict(const std::string& db_path,
                                                            const RoutedRequest& routed) const {
  // One name for each path.
  static const naim::controller::RouteList<bool> credential_paths{
      {"access.ssh-keys.list", true},     {"access.ssh-keys.delete", true},
      {"access.invites.list", true},      {"access.invites.revoke", true},
      {"keys.access.list", true},         {"keys.access.rotate", true},
      {"keys.access.revoke", true},       {"keys.grants.list", true},
      {"keys.grants.revoke", true},       {"access.connections.list", true},
      {"access.connections.update", true}, {"training.links.list", true},
      {"training.links.revoke", true},     {"delegation.peers.list", true},
      {"delegation.peers.revoke", true},
  };
  const auto& method = routed.http().method;
  if (method == "GET" || method == "HEAD" || credential_paths.FindPath(routed) == nullptr) {
    return std::nullopt;
  }
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto session = support_.authenticate_controller_user_session(store, routed.http());
  if (!session || session->second.session_kind != "cli") {
    return std::nullopt;
  }
  return Refuse(403, "browser_session_required",
                "naim-cli cannot change sign-in methods, invites, keys, connections or links of "
                "controllers. Use the Web UI.");
}

HttpResponse CliSessionHttpService::Challenge(naim::ControllerStore& store,
                                              const HttpRequest& request) const {
  const auto host = HttpRequestReader::OwnHostName(request);
  if (!host) {
    return Refuse(403, "unknown_host",
                  "the sign-in with naim-cli needs the address in NAIM_WEBAUTHN_ORIGIN of the "
                  "controller, or an address of its computer");
  }
  const auto body = json::parse(request.body);
  const auto username = body.at("username").get<std::string>();
  const auto fingerprint = body.at("fingerprint").get<std::string>();
  return Answer(
      CliSessions(store, support_.auth_support()).Challenge(*host, username, fingerprint));
}

HttpResponse CliSessionHttpService::Verify(naim::ControllerStore& store,
                                           const HttpRequest& request) const {
  const auto body = json::parse(request.body);
  const auto id = body.at("challenge_id").get<std::string>();
  const auto signature = body.at("signature").get<std::string>();
  return Answer(CliSessions(store, support_.auth_support())
                    .Verify(id, signature, support_.ResolveRequestRemoteAddress(request)));
}

HttpResponse CliSessionHttpService::Answer(const naim::controller::ServiceResult& result) const {
  return Respond(naim::controller::ServiceOutcomeCode::Of(result.outcome), result.payload);
}

HttpResponse CliSessionHttpService::Respond(int status, const json& payload) const {
  return support_.BuildJsonResponse(status, payload, {{"Cache-Control", "no-store"}});
}

HttpResponse CliSessionHttpService::Refuse(int status, const std::string& code,
                                           const std::string& message) const {
  return Respond(status, {{"status", code}, {"message", message}});
}

}  // namespace naim::controller
