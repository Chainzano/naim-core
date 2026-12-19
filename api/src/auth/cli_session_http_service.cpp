#include "naim/api/auth/cli_session_http_service.h"

#include "naim/api/http/route_actions.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/http/http_request_reader.h"
#include "naim/security/crypto_utils.h"

using naim::controller::ControllerTimeSupport;
using naim::controller::HttpRequestReader;
using naim::controller::RoutedRequest;
using nlohmann::json;

namespace {

constexpr int kChallengeSeconds = 5 * 60;
constexpr int kSessionSeconds = 8 * 60 * 60;
// Also the namespace of the SSH signature: a signature for another purpose is
// not valid here.
constexpr auto kPurpose = "naim-cli-auth";

}  // namespace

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
  const auto user = store.LoadUserByUsername(username);
  const auto key = user && !user->disabled
                       ? store.LoadActiveUserSshKeyByFingerprint(user->id, fingerprint)
                       : std::nullopt;
  if (!key) {
    // One answer for all causes: it does not tell which users exist.
    return Refuse(403, "forbidden", "the user does not have this SSH key");
  }
  PendingSshChallenge challenge;
  challenge.challenge_id = naim::RandomTokenBase64(24);
  challenge.cli = true;
  challenge.user_id = user->id;
  challenge.ssh_key_id = key->id;
  challenge.username = user->username;
  challenge.fingerprint = fingerprint;
  challenge.expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(kChallengeSeconds);
  // naim-cli compares the host with the address that it uses. So another
  // server cannot use the message of this controller to sign in here.
  challenge.message = std::string(kPurpose) + "\n" + *host + "\n" + user->username + "\n" +
                      naim::RandomTokenBase64(24) + "\n";
  support_.SavePendingSshChallenge(challenge);
  return Respond(200, {{"challenge_id", challenge.challenge_id}, {"message", challenge.message}});
}

HttpResponse CliSessionHttpService::Verify(naim::ControllerStore& store,
                                           const HttpRequest& request) const {
  const auto body = json::parse(request.body);
  const auto id = body.at("challenge_id").get<std::string>();
  const auto signature = body.at("signature").get<std::string>();
  // One attempt for each challenge.
  const auto challenge = support_.TakePendingCliChallenge(id);
  if (!challenge ||
      challenge->expires_at < ControllerTimeSupport::UtcNowSqlTimestamp()) {
    return Refuse(410, "expired", "the challenge is missing or too old");
  }
  const auto user = store.LoadUserById(challenge->user_id);
  const auto key = store.LoadActiveUserSshKeyById(challenge->ssh_key_id);
  if (!user || user->disabled || !key ||
      !support_.VerifySshDetachedSignature(user->username, key->public_key, challenge->message,
                                           signature, kPurpose)) {
    Audit(store, request, challenge->user_id, "failure", challenge->fingerprint);
    return Refuse(403, "forbidden", "the signature is not valid for an active SSH key");
  }
  store.TouchUserSshKey(key->id, ControllerTimeSupport::UtcNowSqlTimestamp());
  const auto expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(kSessionSeconds);
  const auto token = support_.CreateControllerSession(store, user->id, "cli", "", expires_at);
  // The end of the key or of the user ends only the sessions that exist.
  const auto present = store.LoadUserById(user->id);
  if (!present || present->disabled || !store.LoadActiveUserSshKeyById(key->id)) {
    store.RevokeCliSessionsForUser(user->id, ControllerTimeSupport::UtcNowSqlTimestamp());
    Audit(store, request, user->id, "failure", challenge->fingerprint);
    return Refuse(403, "forbidden", "the signature is not valid for an active SSH key");
  }
  Audit(store, request, user->id, "success", challenge->fingerprint);
  return Respond(200, {{"token", token},
                       {"expires_at", ControllerTimeSupport::FormatApiUtcTimestamp(expires_at)},
                       {"user", support_.BuildUserPayload(*user)}});
}

HttpResponse CliSessionHttpService::Respond(int status, const json& payload) const {
  return support_.BuildJsonResponse(status, payload, {{"Cache-Control", "no-store"}});
}

HttpResponse CliSessionHttpService::Refuse(int status, const std::string& code,
                                           const std::string& message) const {
  return Respond(status, {{"status", code}, {"message", message}});
}

void CliSessionHttpService::Audit(naim::ControllerStore& store, const HttpRequest& request,
                                  int user_id, const std::string& outcome,
                                  const std::string& fingerprint) const {
  store.InsertAuthAuditEvent({0, "cli_session.create", outcome, user_id, "",
                              support_.ResolveRequestRemoteAddress(request),
                              json{{"fingerprint", fingerprint}}.dump(), ""});
}
