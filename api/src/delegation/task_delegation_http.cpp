#include "naim/api/delegation/task_delegation_http.h"

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/service_outcome_code.h"
#include "naim/http/http_request_reader.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include <utility>

namespace naim::controller {
namespace {
using Json = nlohmann::json;

HttpResponse Reply(int status, const Json &body) {
  return {
      status, "application/json", body.dump(), {{"Cache-Control", "no-store"}}};
}
HttpResponse Reply(const ServiceResult &result) {
  return Reply(ServiceOutcomeCode::Of(result.outcome), result.payload);
}
} // namespace

TaskDelegationHttp::TaskDelegationHttp(std::string database, const SignInSettings &sign_in,
                                       const TelemetryLiveStore &telemetry)
    : database_(std::move(database)),
      address_(sign_in),
      delegated_(database_, controller_, telemetry) {}

void TaskDelegationHttp::SetLocalRequest(LocalRequest request) {
  controller_.SetHandler(std::move(request));
}

HttpResponse TaskDelegationHttp::ListTasks(const RoutedRequest &, const Caller &caller) {
  return Reply(200, {{"tasks", delegated_.List(caller.owner)}});
}

HttpResponse TaskDelegationHttp::CreateTask(const RoutedRequest &routed, const Caller &caller) {
  const HttpRequest &request = routed.http();
  if (request.mcp_identity && request.mcp_identity->read_only)
    return Reply(403, {{"error", "read_only_principal"}});
  return Reply(delegated_.Submit(caller.owner, caller.user_id, Json::parse(request.body)));
}

HttpResponse TaskDelegationHttp::ReadTask(const RoutedRequest &routed, const Caller &caller) {
  const auto &id = routed.Argument("id");
  const auto &query = routed.http().query_params;
  const auto cursor = query.find("after");
  auto state = delegated_.tasks().Read(caller.owner, id,
                                       cursor == query.end() ? 0 : std::stoll(cursor->second));
  state["id"] = id;
  return Reply(200, state);
}

HttpResponse TaskDelegationHttp::CancelTask(const RoutedRequest &routed, const Caller &caller) {
  const auto &identity = routed.http().mcp_identity;
  if (identity && identity->read_only)
    return Reply(405, {{"error", "method_not_allowed"}});
  const auto &id = routed.Argument("id");
  auto state = delegated_.tasks().Cancel(caller.owner, id);
  state["id"] = id;
  return Reply(200, state);
}

HttpResponse TaskDelegationHttp::ListInterrupted(const RoutedRequest &, const Caller &) {
  return Reply(200, {{"tasks", delegated_.tasks().Interrupted()}});
}

HttpResponse TaskDelegationHttp::ConfirmStopped(const RoutedRequest &routed, const Caller &caller) {
  const HttpRequest &request = routed.http();
  const auto body = Json::parse(request.body);
  if (body.at("stopped") != true)
    return Reply(422, {{"error", "backend_stop_confirmation_required"}});
  return Reply(200, delegated_.tasks().ConfirmStopped(body.at("peer"), body.at("execution_id"),
                                                      caller.owner));
}

HttpResponse TaskDelegationHttp::ReadIdentity(const RoutedRequest &, const Caller &) {
  return Reply(200, delegated_.tasks().Identity());
}

HttpResponse TaskDelegationHttp::ListPeers(const RoutedRequest &, const Caller &) {
  return Reply(200, {{"peers", delegated_.tasks().Peers()}});
}

HttpResponse TaskDelegationHttp::ApprovePeer(const RoutedRequest &routed, const Caller &) {
  return Reply(201, delegated_.ApprovePeer(Json::parse(routed.http().body)));
}

HttpResponse TaskDelegationHttp::RevokePeer(const RoutedRequest &routed, const Caller &) {
  delegated_.tasks().Revoke(routed.Argument("id"));
  return Reply(200, {{"revoked", true}});
}

HttpResponse TaskDelegationHttp::ListExecutors(const RoutedRequest &, const Caller &) {
  auto left_out = Json::array();
  Json body = {{"executors", delegated_.profiles().Load(&left_out)}};
  if (!left_out.empty())
    body["left_out"] = left_out;
  return Reply(200, body);
}

HttpResponse TaskDelegationHttp::SetExecutors(const RoutedRequest &routed, const Caller &) {
  return Reply(delegated_.profiles().Replace(routed.http().body));
}

std::optional<HttpResponse>
TaskDelegationHttp::Handle(const RoutedRequest &routed) {
  static const RouteActions<bool> exchange{{"peer.delegation", true}};
  static const RouteList<bool> task{{"delegation.tasks.read", true}};
  static const RouteActions<Action> user_actions{
      {"delegation.tasks.list", &TaskDelegationHttp::ListTasks},
      {"delegation.tasks.create", &TaskDelegationHttp::CreateTask},
      {"delegation.tasks.read", &TaskDelegationHttp::ReadTask},
      {"delegation.tasks.cancel", &TaskDelegationHttp::CancelTask},
  };
  static const RouteActions<Action> admin_actions{
      {"delegation.interrupted", &TaskDelegationHttp::ListInterrupted},
      {"delegation.confirm-stopped", &TaskDelegationHttp::ConfirmStopped},
      {"delegation.identity", &TaskDelegationHttp::ReadIdentity},
      {"delegation.peers.list", &TaskDelegationHttp::ListPeers},
      {"delegation.peers.approve", &TaskDelegationHttp::ApprovePeer},
      {"delegation.peers.revoke", &TaskDelegationHttp::RevokePeer},
      {"delegation.executors.list", &TaskDelegationHttp::ListExecutors},
      {"delegation.executors.set", &TaskDelegationHttp::SetExecutors},
  };
  if (!exchange.HasPath(routed) && !user_actions.HasPath(routed) &&
      !admin_actions.HasPath(routed))
    return std::nullopt;
  const HttpRequest &request = routed.http();
  try {
    if (request.body.size() > 6 * 1024 * 1024)
      return Reply(413, {{"error", "message_too_large"}});
    if (exchange.HasPath(routed)) {
      if (request.method != "POST")
        return Reply(405, {{"error", "method_not_allowed"}});
      try {
        return Reply(200, delegated_.tasks().Receive(Json::parse(request.body)));
      } catch (const std::exception &) {
        return Reply(403, {{"error", "approved_signed_peer_required"}});
      }
    }
    ControllerStore store(database_);
    const auto principal =
        AuthSupportService().AuthenticateControllerUserSession(store, naim::controller::AuthRequestCredentials::From(request));
    if (!principal)
      return Reply(401, {{"error", "authentication_required"}});
    const Caller caller{
        principal->first.id,
        "user-" + std::to_string(principal->first.id) +
            (request.mcp_identity
                 ? ":key-" + naim::ComputeSha256Hex(request.mcp_identity->key_id)
                 : "")};
    if (request.method != "GET" && request.method != "HEAD") {
      const auto origin = request.headers.find("origin");
      if (origin != request.headers.end() &&
          origin->second != address_.WebAuthnOrigin(request))
        return Reply(403, {{"error", "same_origin_required"}});
      const auto content = request.headers.find("content-type");
      if (content == request.headers.end() ||
          !content->second.starts_with("application/json"))
        return Reply(415, {{"error", "json_required"}});
    }
    if (const auto *action = user_actions.Find(routed))
      return (this->**action)(routed, caller);
    if (task.HasPath(routed))
      return Reply(405, {{"error", "method_not_allowed"}});
    if (principal->first.role != "admin" || request.mcp_identity)
      return Reply(403, {{"error", "administrator_session_required"}});
    if (const auto *action = admin_actions.Find(routed))
      return (this->**action)(routed, caller);
    return Reply(405, {{"error", "method_not_allowed"}});
  } catch (const TaskDelegationError &error) {
    return Reply(
        error.code() == "no_capacity"      ? 503
        : error.code() == "task_not_found" ? 404
                                           : 409,
        {{"error", {{"code", error.code()}, {"message", error.what()}}}});
  } catch (const Json::exception &) {
    return Reply(422, {{"error", "invalid_task_contract"}});
  } catch (const std::invalid_argument &) {
    return Reply(422, {{"error", "invalid_task_parameters"}});
  } catch (const std::exception &) {
    return Reply(503, {{"error", "task_service_unavailable"}});
  }
}

} // namespace naim::controller
