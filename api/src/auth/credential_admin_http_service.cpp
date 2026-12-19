#include "naim/api/auth/credential_admin_http_service.h"

#include <charconv>
#include <limits>

#include "naim/api/http/route_actions.h"
#include "naim/control/auth/plane_service_tokens.h"
#include "naim/control/auth/training_operators.h"
#include "naim/control/interaction/service_conversation_admin_service.h"
#include "naim/state/interaction_owner_count_mismatch.h"
#include "naim/state/plane_service_name.h"
#include "naim/state/sqlite_store.h"

using naim::controller::AuditActor;
using naim::controller::PlaneServiceTokens;
using naim::controller::RoutedRequest;
using naim::controller::ServiceConversationAdminService;
using naim::controller::TrainingOperators;
using nlohmann::json;

CredentialAdminHttpService::CredentialAdminHttpService(const AuthHttpSupport& support)
    : support_(support) {}

std::optional<HttpResponse> CredentialAdminHttpService::HandleRequest(
    const std::string& db_path, const RoutedRequest& routed) const {
  static const naim::controller::RouteActions<Action> actions{
      {"planes.service-tokens.issue", &CredentialAdminHttpService::IssueServiceToken},
      {"planes.service-tokens.revoke", &CredentialAdminHttpService::RevokeServiceToken},
      {"keys.conversations.read", &CredentialAdminHttpService::ShowConversations},
      {"keys.conversations.delete", &CredentialAdminHttpService::DeleteConversations},
      {"training.operators.grant", &CredentialAdminHttpService::GrantTrainingOperator},
      {"training.operators.revoke", &CredentialAdminHttpService::RevokeTrainingOperator},
  };
  if (!actions.HasPath(routed)) {
    return std::nullopt;
  }
  const HttpRequest& request = routed.http();
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto session = support_.authenticate_controller_user_session(store, request);
    if (!session) {
      return Refuse(401, "unauthorized", "authentication required");
    }
    if (session->second.session_kind != "web" || session->first.role != "admin") {
      return Refuse(403, "forbidden", "administrator browser session required");
    }
    const auto* action = actions.Find(routed);
    if (action == nullptr) {
      return Refuse(405, "method_not_allowed", "the route does not have this method");
    }
    if (!support_.IsSameOriginRequest(request)) {
      return Refuse(403, "same_origin_json_required", "send JSON from the controller origin");
    }
    return (this->**action)(store, routed,
                            AuditActor{session->first.id,
                                       support_.ResolveRequestRemoteAddress(request)});
  } catch (const std::exception& error) {
    return Refuse(500, "internal_error", error.what());
  }
}

HttpResponse CredentialAdminHttpService::IssueServiceToken(naim::ControllerStore& store,
                                                           const RoutedRequest& routed,
                                                           const AuditActor& actor) const {
  if (auto refused = RefuseServiceToken(store, routed)) {
    return *refused;
  }
  const auto& plane = routed.Argument("id");
  const auto& service = routed.Argument("name");
  const auto token = PlaneServiceTokens::NewToken();
  PlaneServiceTokens(store).Save(plane, service, token, actor);
  return Respond(201, {{"status", "issued"},
                       {"plane", plane},
                       {"service", service},
                       {"token", token},
                       {"token_visible_once", true}});
}

HttpResponse CredentialAdminHttpService::RevokeServiceToken(naim::ControllerStore& store,
                                                            const RoutedRequest& routed,
                                                            const AuditActor& actor) const {
  if (auto refused = RefuseServiceToken(store, routed)) {
    return *refused;
  }
  const auto& plane = routed.Argument("id");
  const auto& service = routed.Argument("name");
  const bool revoked = PlaneServiceTokens(store).Revoke(plane, service, actor);
  return Respond(200, {{"status", revoked ? "revoked" : "absent"},
                       {"plane", plane},
                       {"service", service}});
}

HttpResponse CredentialAdminHttpService::ShowConversations(naim::ControllerStore& store,
                                                           const RoutedRequest& routed,
                                                           const AuditActor&) const {
  if (auto refused = RefuseConversations(store, routed)) {
    return *refused;
  }
  return Respond(200, ServiceConversationAdminService().Show(store, routed.Argument("id"),
                                                             routed.Argument("account_id")));
}

HttpResponse CredentialAdminHttpService::DeleteConversations(naim::ControllerStore& store,
                                                             const RoutedRequest& routed,
                                                             const AuditActor& actor) const {
  if (auto refused = RefuseConversations(store, routed)) {
    return *refused;
  }
  const auto body = json::parse(routed.http().body, nullptr, false);
  const auto expected = body.is_object() ? body.value("expected_sessions", json()) : json();
  if (!expected.is_number_integer() || expected < 1 ||
      expected > std::numeric_limits<int>::max()) {
    return Refuse(400, "bad_request",
                  "expected_sessions must be a whole number of 1 or more. Read the "
                  "conversations of the service account to get it.");
  }
  try {
    return Respond(200, ServiceConversationAdminService().Delete(
                            store, store.db_path(), routed.Argument("id"),
                            routed.Argument("account_id"), expected.get<int>(), actor));
  } catch (const naim::InteractionOwnerCountMismatch& error) {
    return Refuse(409, "session_count_changed", error.what());
  }
}

HttpResponse CredentialAdminHttpService::GrantTrainingOperator(naim::ControllerStore& store,
                                                               const RoutedRequest& routed,
                                                               const AuditActor& actor) const {
  return SetTrainingOperator(store, routed, actor, true);
}

HttpResponse CredentialAdminHttpService::RevokeTrainingOperator(naim::ControllerStore& store,
                                                                const RoutedRequest& routed,
                                                                const AuditActor& actor) const {
  return SetTrainingOperator(store, routed, actor, false);
}

HttpResponse CredentialAdminHttpService::SetTrainingOperator(naim::ControllerStore& store,
                                                             const RoutedRequest& routed,
                                                             const AuditActor& actor,
                                                             bool enabled) const {
  const auto& text = routed.Argument("user_id");
  int id = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
  const bool valid = error == std::errc() && end == text.data() + text.size() && id > 0;
  const auto user = valid ? store.LoadUserById(id) : std::nullopt;
  if (!user) {
    return Refuse(404, "not_found", "user not found");
  }
  if (!TrainingOperators(store).Set(*user, enabled, actor)) {
    return Refuse(409, "administrator_role", "an administrator cannot be a training operator");
  }
  return Respond(200, {{"id", user->id},
                       {"username", user->username},
                       {"role", TrainingOperators::RoleName(enabled)}});
}

std::optional<HttpResponse> CredentialAdminHttpService::RefuseServiceToken(
    const naim::ControllerStore& store, const RoutedRequest& routed) const {
  if (!naim::PlaneServiceName::IsValid(routed.Argument("name"))) {
    return Refuse(400, "bad_request",
                  "the name of a service uses a-z, 0-9 and '-' (at most 63 characters)");
  }
  if (!store.LoadPlane(routed.Argument("id"))) {
    return Refuse(404, "not_found", "plane not found");
  }
  return std::nullopt;
}

std::optional<HttpResponse> CredentialAdminHttpService::RefuseConversations(
    const naim::ControllerStore& store, const RoutedRequest& routed) const {
  if (!store.LoadPlane(routed.Argument("id"))) {
    return Refuse(404, "not_found", "plane not found");
  }
  if (!store.LoadServiceAccountById(routed.Argument("account_id"))) {
    return Refuse(404, "not_found", "service account not found");
  }
  return std::nullopt;
}

HttpResponse CredentialAdminHttpService::Refuse(int status, const std::string& code,
                                                const std::string& message) const {
  return Respond(status, {{"status", code}, {"message", message}});
}

HttpResponse CredentialAdminHttpService::Respond(int status, const json& payload) const {
  return support_.build_json_response(status, payload, {{"Cache-Control", "no-store"}});
}
