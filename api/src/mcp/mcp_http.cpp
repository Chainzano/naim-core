#include "naim/api/mcp/mcp_http.h"
#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/mcp/mcp_reply.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/http/http_request_reader.h"
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace naim::controller {
namespace {
using Json = nlohmann::json;

enum class Action {
  kCatalog,
  kSkill,
  kList,
  kIssue,
  kRead,
  kUpdate,
  kImpact,
  kAudit,
  kRotate,
  kRevoke,
};

Json Body(const HttpRequest &request) {
  if (request.body.size() > 2 * 1024 * 1024)
    throw std::invalid_argument("Use a request smaller than 2 MiB.");
  return request.body.empty() ? Json::object() : Json::parse(request.body);
}
bool PersonalWrite(const HttpRequest &request, AuthSupportService &auth) {
  if (request.method == "GET")
    return true;
  const auto origin = request.headers.find("origin");
  if (origin != request.headers.end() &&
      origin->second != naim::controller::HttpRequestReader::WebAuthnOrigin(request))
    return false;
  const auto type = request.headers.find("content-type");
  return type != request.headers.end() &&
         type->second.starts_with("application/json");
}
void StopKeyRuns(ControllerStore &store, const std::string &id, int owner,
                 const McpDispatch &dispatch) {
  TrainingArtifactCleanup(store).ReconcileKeyAccess();
  for (const auto &record : store.LoadModelTrainingRuns(true)) {
    const auto run = Json::parse(record.payload_json);
    if (run.value("mcp_key_id", std::string{}) != id ||
        run.value("workflow_finished", false))
      continue;
    HttpRequest stop;
    stop.method = "POST";
    stop.path = "/api/v1/training/runs/" + record.id + "/stop";
    stop.body = "{}";
    stop.headers["content-type"] = "application/json";
    stop.mcp_identity = McpRequestIdentity{owner, id};
    // The workflow pump also enforces this state after expiry or role changes.
    dispatch(stop);
  }
}
} // namespace

std::optional<HttpResponse> HandleMcpRequest(const std::string &database,
                                             AuthSupportService &auth,
                                             const RoutedRequest &routed,
                                             const McpDispatch &dispatch) {
  static const RouteActions<Action> actions{
      {"keys.mcp.catalog", Action::kCatalog},
      {"keys.mcp.skill", Action::kSkill},
      {"keys.mcp.list", Action::kList},
      {"keys.mcp.create", Action::kIssue},
      {"keys.mcp.read", Action::kRead},
      {"keys.mcp.update", Action::kUpdate},
      {"keys.mcp.impact", Action::kImpact},
      {"keys.mcp.audit", Action::kAudit},
      {"keys.mcp.rotate", Action::kRotate},
      {"keys.mcp.revoke", Action::kRevoke},
  };
  const auto *path = actions.FindPath(routed);
  if (path == nullptr)
    return std::nullopt;
  const auto &request = routed.http();
  // nullptr: a wrong method for the path.
  const auto *action = actions.Find(routed);
  const auto is = [action](Action kind) {
    return action != nullptr && *action == kind;
  };
  ControllerStore store(database);
  store.Initialize();
  McpKeys keys(database);
  try {
    const auto session = auth.AuthenticateControllerUserSession(store, naim::controller::AuthRequestCredentials::From(request));
    if (!session || session->second.session_kind != "web")
      return McpReply::Of(401, {{"code", "personal_browser_session_required"}});
    // A login link session cannot issue, change or revoke access keys.
    if (session->second.login_link_id > 0 && request.method != "GET")
      return McpReply::Of(403, {{"code", "login_link_session_restricted"}});
    if (!PersonalWrite(request, auth))
      return McpReply::Of(403, {{"code", "same_origin_json_required"}});
    const int owner = session->first.id;
    const bool admin = session->first.role == "admin";
    if (is(Action::kCatalog))
      return McpReply::Of(200, {{"modules", McpKeys::Modules()},
                         {"owner_role", session->first.role},
                         {"owner_user_id", owner}});
    if (is(Action::kSkill)) {
      const char *configured = std::getenv("NAIM_MCP_SKILL_ARCHIVE");
      std::ifstream file(
          configured && *configured ? configured : "/runtime/mcp/naim-mcp.zip",
          std::ios::binary);
      if (!file)
        return McpReply::Of(503, {{"code", "skill_archive_unavailable"}});
      std::ostringstream data;
      data << file.rdbuf();
      return HttpResponse{
          200,
          "application/zip",
          data.str(),
          {{"Cache-Control", "no-store"},
           {"Content-Disposition", "attachment; filename=naim-mcp.zip"},
           {"X-Content-Type-Options", "nosniff"}}};
    }
    if (*path == Action::kList || *path == Action::kIssue) {
      if (is(Action::kList))
        return McpReply::Of(
            200,
            {{"keys", keys.List(owner, admin && request.query_params.contains(
                                                    "all"))}});
      if (is(Action::kIssue))
        return McpReply::Of(201, keys.Issue(owner, Body(request)));
      return McpReply::Of(405, {{"code", "method_not_allowed"}});
    }
    if (*path != Action::kCatalog && *path != Action::kSkill) {
      const auto &id = routed.Argument("id");
      const auto key = keys.Read(id);
      if (key.at("owner_user_id") != owner && !admin)
        return McpReply::Of(404, {{"code", "key_not_found"}});
      if (is(Action::kImpact)) {
        Json active = Json::array();
        for (const auto &record : store.LoadModelTrainingRuns(true)) {
          const auto run = Json::parse(record.payload_json);
          if (run.value("mcp_key_id", std::string{}) == id &&
              !run.value("workflow_finished", false))
            active.push_back({{"id", record.id},
                              {"name", run.value("output_name", record.id)},
                              {"status", run.value("status", std::string{})}});
        }
        return McpReply::Of(200, {{"active_runs", active}});
      }
      if (is(Action::kAudit))
        return McpReply::Of(200, {{"items", keys.AuditList(id)}});
      if (is(Action::kRead))
        return McpReply::Of(200, {{"key", key}});
      // An administrator may revoke another user's key, but cannot obtain its
      // secret or broaden it.
      if (key.at("owner_user_id") != owner && *path != Action::kRevoke)
        return McpReply::Of(403, {{"code", "key_owner_required"}});
      if (is(Action::kRotate))
        return McpReply::Of(200, keys.Rotate(id));
      if (is(Action::kUpdate) || is(Action::kRevoke)) {
        auto input = Body(request);
        if (*action == Action::kRevoke) {
          input = {{"revision", key.at("revision")},
                   {"revoked", true},
                   {"enabled", false}};
        }
        const auto updated = keys.Update(id, input);
        if (!McpKeys::Allows(updated, "training", true))
          StopKeyRuns(store, id, key.at("owner_user_id"), dispatch);
        return McpReply::Of(200, {{"key", updated}});
      }
    }
    return McpReply::Of(404, {{"code", "mcp_route_not_found"}});
  } catch (...) {
    return McpReply::OfCurrentException();
  }
}
} // namespace naim::controller
