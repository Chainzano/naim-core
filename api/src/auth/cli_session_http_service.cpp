#include "naim/api/auth/cli_session_http_service.h"

#include "naim/api/http/route_actions.h"
#include "naim/control/auth/cli_sessions.h"
#include "naim/control/auth/ssh_registration.h"
#include "naim/control/infra/service_outcome_code.h"
#include "naim/http/http_request_reader.h"

namespace naim::controller {

using nlohmann::json;

CliSessionHttpService::CliSessionHttpService(const AuthHttpSupport& support) : support_(support) {}

std::optional<HttpResponse> CliSessionHttpService::HandleRequest(
    const std::string& db_path, const RoutedRequest& routed) const {
  static const naim::controller::RouteActions<Action> actions{
      {"sign-in.ssh.register.begin", &CliSessionHttpService::Begin},
      {"sign-in.ssh.register.finish", &CliSessionHttpService::Finish},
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
  if ((*action == &CliSessionHttpService::Begin || *action == &CliSessionHttpService::Finish) &&
      !support_.IsSecureRequestTransport(routed.http())) {
    return Refuse(403, "secure_transport_required", "Use HTTPS or a local loopback address.");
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

HttpResponse CliSessionHttpService::Begin(naim::ControllerStore& store,
                                          const HttpRequest& request) const {
  const auto host = support_.address().OwnHostName(request);
  if (!host) {
    return Refuse(403, "unknown_host", "Use the controller address.");
  }
  const auto body = json::parse(request.body);
  return Answer(SshRegistration(store, support_.auth_support(), support_.links())
                    .Begin(*host, body.at("username").get<std::string>(),
                           body.at("invite_token").get<std::string>(),
                           body.at("public_key").get<std::string>()));
}

HttpResponse CliSessionHttpService::Finish(naim::ControllerStore& store,
                                           const HttpRequest& request) const {
  const auto host = support_.address().OwnHostName(request);
  if (!host) {
    return Refuse(403, "unknown_host", "Use the controller address.");
  }
  const auto body = json::parse(request.body);
  return Answer(SshRegistration(store, support_.auth_support(), support_.links())
                    .Finish(*host, body.at("challenge_id").get<std::string>(),
                            body.at("signature").get<std::string>(),
                            support_.ResolveRequestRemoteAddress(request)));
}

HttpResponse CliSessionHttpService::Challenge(naim::ControllerStore& store,
                                              const HttpRequest& request) const {
  const auto host = support_.address().OwnHostName(request);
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
