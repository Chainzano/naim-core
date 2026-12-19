#include "naim/api/skills/plane_skill_call_http_service.h"

#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/api/http/route_actions.h"
#include "naim/control/interaction/interaction_service.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

namespace {

using nlohmann::json;

HttpResponse JsonReply(int status, const json& body) {
  HttpResponse response;
  response.status_code = status;
  response.body = body.dump();
  return response;
}

HttpResponse Reply(const PlaneSkillCallReply& reply) {
  if (!reply.raw) return JsonReply(reply.status_code, reply.body);
  HttpResponse response;
  response.status_code = reply.status_code;
  response.body = *reply.raw;
  return response;
}

HttpResponse ErrorReply(int status, const std::string& code, const std::string& message) {
  return Reply(SkillCallRouteError(status, code, message));
}

// The ids of the naim_ctx and naim_skill_exec calls in the messages.
std::vector<std::string> ClientCallIds(const json& messages) {
  std::vector<std::string> ids;
  for (const auto& message : messages) {
    if (!message.is_object() || !message.value("tool_calls", json()).is_array()) continue;
    for (const auto& call : message.at("tool_calls")) {
      const auto name = PlaneToolCallName(call);
      if (name == kNaimCtxTool || name == kNaimSkillExecTool) {
        ids.push_back(call.value("id", std::string{}));
      }
    }
  }
  return ids;
}

// A new run: one skill_run call through the plane tools loop. A resume:
// the history of the client calls and their answers, as in a chat request.
HttpResponse RunSkill(const std::shared_ptr<const PlaneTools>& tools, const json& body) {
  PlaneToolsLoop loop(tools, nullptr);
  const auto tool_required = [](const json& message) {
    return JsonReply(200, json{{"status", "tool_required"}, {"message", message}});
  };
  const auto completed = [](const std::string& content) {
    return JsonReply(200, json{{"status", "completed"},
                               {"result", ParsePlaneToolJson(content, json(nullptr))}});
  };
  if (body.contains("messages")) {
    const auto ids = ClientCallIds(body.at("messages"));
    if (ids.empty()) {
      return ErrorReply(400, "invalid_request",
                        "messages need a naim_ctx or naim_skill_exec call and its answer");
    }
    json payload{{"messages", body.at("messages")}};
    if (const auto client = loop.Begin(&payload)) return tool_required(*client);
    // The rewritten history ends with the skill_run call and its result.
    for (auto message = payload.at("messages").rbegin(); message != payload.at("messages").rend();
         ++message) {
      if (message->value("role", std::string{}) == "tool" &&
          message->value("tool_call_id", std::string{}) == ids.back() &&
          message->value("content", json()).is_string()) {
        return completed(message->at("content").get<std::string>());
      }
    }
    return ErrorReply(400, "invalid_request", "messages have no answer of the last client call");
  }
  json arguments{{"skillId", body.at("skillId")}, {"arguments", body.at("arguments")}};
  if (body.contains("version")) arguments["version"] = body.at("version");
  const auto id = "run-" + naim::ComputeSha256Hex(naim::RandomTokenBase64(16)).substr(0, 24);
  const json assistant{
      {"role", "assistant"},
      {"content", nullptr},
      {"tool_calls",
       json::array({{{"id", id},
                     {"type", "function"},
                     {"function", {{"name", kSkillRunTool}, {"arguments", arguments.dump()}}}}})}};
  auto round = loop.Execute(assistant);
  if (round.step == PlaneToolsLoop::Step::kClient) return tool_required(round.client_message);
  if (round.results.empty()) return ErrorReply(500, "internal_error", "skill_run gave no result");
  return completed(round.results.at(0).at("content").get<std::string>());
}

}  // namespace

PlaneSkillCallHttpService::PlaneSkillCallHttpService(PrepareFn prepare)
    : prepare_(std::move(prepare)) {}

std::optional<HttpResponse> PlaneSkillCallHttpService::Handle(
    const RoutedRequest& routed, const std::string& owner_kind,
    std::optional<int> owner_user_id) const {
  static const RouteActions<Kind> routes{
      {"chat.skills.package", Kind::kPackage},
      {"chat.skills.context", Kind::kCtx},
      {"chat.skills.run", Kind::kRun},
  };
  const auto* route = routes.FindPath(routed);
  if (route == nullptr) {
    return std::nullopt;
  }
  const Kind kind = *route;
  const auto& request = routed.http();
  if (routes.Find(routed) == nullptr) {
    const std::string method = kind == Kind::kPackage ? "GET" : "POST";
    return ErrorReply(405, "method_not_allowed", "this route accepts " + method);
  }
  json body = json::object();
  if (kind != Kind::kPackage) {
    body = json::parse(request.body.empty() ? "{}" : request.body, nullptr, false);
    if (!body.is_object()) return ErrorReply(400, "invalid_request", "the body is a JSON object");
  }
  InteractionRequestContext context;
  context.request_id = "skill-call-route";
  context.owner_kind = owner_kind;
  context.owner_user_id = owner_user_id;
  if (const auto session = request.query_params.find("session_id");
      session != request.query_params.end() && !session->second.empty()) {
    context.requested_session_id = session->second;
  }
  context.payload = json{{"messages", json::array()}};
  if (kind == Kind::kRun) {
    const bool resume = body.contains("messages");
    for (const auto& [key, value] : body.items()) {
      if (key != "skillId" && key != "version" && key != "arguments" && key != "naim_ctx" &&
          key != "messages") {
        return ErrorReply(400, "invalid_request", "unknown field " + key);
      }
    }
    if (resume ? (!body.at("messages").is_array() || body.contains("skillId"))
               : (!body.value("skillId", json()).is_string() ||
                  !body.value("arguments", json()).is_object() ||
                  (body.contains("version") && !body.at("version").is_number_integer()))) {
      return ErrorReply(400, "invalid_request",
                        "the body is {skillId, version?, arguments, naim_ctx?} or "
                        "{messages, naim_ctx?}");
    }
    if (body.contains("naim_ctx")) {
      if (const auto invalid = ParseNaimCtx(body.at("naim_ctx"), &context.naim_ctx_capabilities,
                                            &context.naim_ctx_executor)) {
        return ErrorReply(400, "malformed_request", invalid->second);
      }
    }
    if (resume) context.payload["messages"] = body.at("messages");
  }
  std::optional<InteractionValidationError> error;
  const auto tools = prepare_(routed.Argument("id"), context, &error);
  if (error) {
    return JsonReply(400, json{{"error", error->code}, {"message", error->message},
                               {"details", error->details}});
  }
  if (!tools) {
    return ErrorReply(404, "skill_unavailable", "the plane has no available program skill");
  }
  try {
    switch (kind) {
      case Kind::kPackage:
        return Reply(LoadSkillCallPackage(*tools, routed.Argument("call_id"),
                                          routed.Argument("sha256")));
      case Kind::kCtx:
        return Reply(ServeSkillCallCtx(*tools, routed.Argument("call_id"), body));
      case Kind::kRun:
        return RunSkill(tools, body);
    }
  } catch (const InteractionUpstreamHttpError& failure) {
    return JsonReply(failure.status_code(), json{{"error", failure.code()},
                                                 {"message", failure.user_message()},
                                                 {"retryable", failure.retryable()}});
  }
  return std::nullopt;
}

}  // namespace naim::controller
