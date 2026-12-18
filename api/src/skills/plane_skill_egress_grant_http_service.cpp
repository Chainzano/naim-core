#include "naim/api/skills/plane_skill_egress_grant_http_service.h"

#include <stdexcept>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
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

bool PathPart(std::string_view value) {
  return !value.empty() && value.size() <= 128 && value.find('/') == std::string_view::npos;
}

bool GrantId(std::string_view value) {
  return value.size() == 64 &&
         value.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

}  // namespace

std::optional<HttpResponse> PlaneSkillEgressGrantHttpService::TryHandle(
    const std::string& db_path, AuthSupportService& auth, const HttpRequest& request) const {
  constexpr std::string_view kPrefix = "/api/v1/planes/";
  constexpr std::string_view kSkills = "/skills/";
  constexpr std::string_view kGrants = "/egress-grants";
  const std::string_view path = request.path;
  if (!path.starts_with(kPrefix)) return std::nullopt;
  const auto skills_at = path.find(kSkills, kPrefix.size());
  const auto grants_at = path.find(kGrants);
  if (skills_at == std::string_view::npos || grants_at == std::string_view::npos ||
      grants_at <= skills_at + kSkills.size()) {
    return std::nullopt;
  }
  const auto plane = path.substr(kPrefix.size(), skills_at - kPrefix.size());
  const auto skill = path.substr(skills_at + kSkills.size(),
                                 grants_at - skills_at - kSkills.size());
  const auto rest = path.substr(grants_at + kGrants.size());
  if (!PathPart(plane) || !PathPart(skill) ||
      !(rest.empty() || (rest.front() == '/' && GrantId(rest.substr(1))))) {
    return Error(404, "not_found", "unknown egress grant route");
  }
  const bool list = rest.empty() && request.method == "GET";
  const bool add = rest.empty() && request.method == "POST";
  const bool revoke = !rest.empty() && request.method == "DELETE";
  if (!list && !add && !revoke) {
    return Error(405, "method_not_allowed", "use GET, POST or DELETE");
  }
  const std::string plane_name(plane);
  const std::string skill_id(skill);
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
  const PlaneSkillEgressGrantService grants;
  try {
    if (list) return Respond(200, grants.List(db_path, plane_name, skill_id, owner));
    if (add) {
      const auto body = json::parse(request.body, nullptr, false);
      if (body.is_discarded()) return Error(400, "invalid_request", "the body is not JSON");
      return Respond(200, grants.Add(db_path, plane_name, skill_id, body, owner));
    }
    return Respond(200, grants.Revoke(db_path, plane_name, skill_id,
                                      std::string(rest.substr(1)), owner));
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
