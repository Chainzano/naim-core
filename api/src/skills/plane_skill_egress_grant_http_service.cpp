#include "naim/api/skills/plane_skill_egress_grant_http_service.h"

#include <stdexcept>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/control/skills/plane_skill_catalog_service.h"
#include "naim/control/skills/plane_skill_egress_grant_service.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {
namespace {

using nlohmann::json;

HttpResponse Respond(int status, const json& body) {
  HttpResponse response;
  response.status_code = status;
  response.content_type = "application/json";
  response.body = body.dump();
  response.headers["Cache-Control"] = "no-store";
  return response;
}

HttpResponse Error(int status, std::string_view code, const std::string& message) {
  return Respond(status, json{{"status", code}, {"error", {{"code", code}}}, {"message", message}});
}

bool ValidName(std::string_view value) { return value.size() <= 128; }

bool GrantId(std::string_view value) {
  return value.size() == 64 &&
         value.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

}  // namespace

std::optional<HttpResponse> PlaneSkillEgressGrantHttpService::TryHandle(
    const std::string& db_path, AuthSupportService& auth, const RoutedRequest& routed) const {
  static const RouteActions<Action> actions{
      {"planes.skills.grants.list", Action::kList},
      {"planes.skills.grants.add", Action::kAdd},
      {"planes.skills.grants.revoke", Action::kRevoke},
  };
  if (!actions.HasPath(routed)) {
    return std::nullopt;
  }
  const auto& request = routed.http();
  const auto& plane_name = routed.Argument("id");
  const auto& skill_id = routed.Argument("skill_id");
  const auto grant_id = routed.arguments().find("grant_id");
  if (!ValidName(plane_name) || !ValidName(skill_id) ||
      (grant_id != routed.arguments().end() && !GrantId(grant_id->second))) {
    return Error(404, "not_found", "unknown egress grant route");
  }
  const auto* action = actions.Find(routed);
  if (action == nullptr) {
    return Error(405, "method_not_allowed", "use GET, POST or DELETE");
  }
  // A grant is a device flow of a user or a service: no MCP key.
  if (request.mcp_identity.has_value()) {
    return Error(403, "forbidden", "egress grants are not available to MCP keys");
  }
  std::string owner;
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto authenticated = auth.AuthenticatePlaneRequest(store, naim::controller::AuthRequestCredentials::From(request), plane_name);
    if (!authenticated.has_value()) {
      return Error(401, "unauthorized", "a plane credential is required");
    }
    const auto& session = authenticated->second;
    // Only a named principal owns a grant: a service account with its id or
    // a stored user (also through an earlier plane-bound session of that
    // user). Sessions without one get no grant.
    if (session.session_kind == "service" && !session.principal_id.empty()) {
      owner = "service:" + session.principal_id;
    } else if (session.session_kind != "secured_ssh" && authenticated->first.id > 0) {
      owner = "user:" + std::to_string(authenticated->first.id);
    }
    if (owner.empty()) {
      return Error(403, "forbidden", "egress grants need a named principal");
    }
  } catch (const std::exception&) {
    return Error(500, "internal_error", "authentication failed");
  }
  const PlaneSkillEgressGrantService grants(nodes_);
  try {
    if (*action == Action::kList) {
      return Respond(200, grants.List(db_path, plane_name, skill_id, owner));
    }
    if (*action == Action::kAdd) {
      const auto body = json::parse(request.body, nullptr, false);
      if (body.is_discarded()) return Error(400, "invalid_request", "the body is not JSON");
      return Respond(200, grants.Add(db_path, plane_name, skill_id, body, owner));
    }
    return Respond(200, grants.Revoke(db_path, plane_name, skill_id,
                                      grant_id->second, owner));
  } catch (const PlaneSkillEgressGrantService::Forbidden& error) {
    return Error(403, "forbidden", error.what());
  } catch (const PlaneSkillCatalogService::NotFound& error) {
    return Error(404, "not_found", error.what());
  } catch (const std::invalid_argument& error) {
    return Error(400, "invalid_request", error.what());
  } catch (const std::exception&) {
    return Error(500, "internal_error", "the egress grant request failed");
  }
}

}  // namespace naim::controller
