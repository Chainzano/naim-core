#include "naim/api/skills/skills_factory_http_service.h"
#include "naim/api/http/route_actions.h"
#include "naim/http/http_message_support.h"

#include <cstdlib>
#include <stdexcept>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace naim::controller {

namespace {

using nlohmann::json;

HttpResponse BuildJsonResponse(int status_code, const json& payload) {
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.body = payload.dump(2);
  return response;
}

HttpResponse Error(int status_code, const char* status, const std::string& message,
                   const std::string& path) {
  return BuildJsonResponse(status_code,
                           json{{"status", status}, {"message", message}, {"path", path}});
}

int VersionNumber(const std::string& text) {
  if (text.empty() || text.size() > 9 ||
      text.find_first_not_of("0123456789") != std::string::npos || text.front() == '0') {
    throw std::invalid_argument("invalid version number " + text);
  }
  return std::atoi(text.c_str());
}

}  // namespace

SkillsFactoryHttpService::SkillsFactoryHttpService(const ControllerRequestSupport& request_support,
                                                   SkillsFactoryService service,
                                                   std::optional<std::string> upstream_target)
    : request_support_(request_support),
      service_(std::move(service)),
      upstream_target_(std::move(upstream_target)) {}

std::string SkillsFactoryHttpService::BuildPathAndQuery(const HttpRequest& request) {
  if (request.query_params.empty()) {
    return request.path;
  }
  std::string path = request.path + "?";
  bool first = true;
  for (const auto& [key, value] : request.query_params) {
    if (!first) {
      path += "&";
    }
    first = false;
    path += key + "=" + value;
  }
  return path;
}

std::vector<std::pair<std::string, std::string>> SkillsFactoryHttpService::BuildProxyHeaders(
    const HttpRequest& request) {
  std::vector<std::pair<std::string, std::string>> headers;
  const auto content_type = request.headers.find("content-type");
  if (content_type != request.headers.end() && !content_type->second.empty()) {
    headers.emplace_back("Content-Type", content_type->second);
  }
  const auto accept = request.headers.find("accept");
  if (accept != request.headers.end() && !accept->second.empty()) {
    headers.emplace_back("Accept", accept->second);
  }
  return headers;
}

HttpResponse SkillsFactoryHttpService::ProxyRequest(const HttpRequest& request) const {
  if (!upstream_target_.has_value()) {
    throw std::runtime_error("skills factory upstream is not configured");
  }
  return SendControllerHttpRequest(ParseControllerEndpointTarget(*upstream_target_),
                                   request.method, BuildPathAndQuery(request), request.body,
                                   BuildProxyHeaders(request));
}

std::optional<HttpResponse> SkillsFactoryHttpService::HandleRequest(
    const std::string& db_path, const std::string& default_artifacts_root,
    const RoutedRequest& request) const {
  static const RouteActions<Action> actions{
      {"skills.list", Action::kList},
      {"skills.create", Action::kCreate},
      {"skills.read", Action::kRead},
      {"skills.update", Action::kUpdate},
      {"skills.delete", Action::kDelete},
      {"skills.groups.create", Action::kCreateGroup},
      {"skills.groups.rename", Action::kRenameGroup},
      {"skills.groups.delete", Action::kDeleteGroup},
      {"skills.version.create", Action::kCreateVersion},
      {"skills.version.read", Action::kReadVersion},
      {"skills.version.package", Action::kReadPackage},
      {"skills.version.approve", Action::kApproveVersion},
      {"skills.version.revoke", Action::kRevokeVersion},
  };
  if (!actions.HasPath(request)) {
    return std::nullopt;
  }
  if (upstream_target_.has_value()) {
    try {
      return ProxyRequest(request.http());
    } catch (const std::exception&) {
    }
  }
  return HandleLocal(db_path, default_artifacts_root, request, actions.Find(request));
}

HttpResponse SkillsFactoryHttpService::HandleLocal(const std::string& db_path,
                                                   const std::string& default_artifacts_root,
                                                   const RoutedRequest& routed,
                                                   const Action* action) const {
  const auto& request = routed.http();
  const auto body = [&] { return HttpMessageSupport::ParseJsonBody(request); };
  const auto ok = [](const json& payload) { return BuildJsonResponse(200, payload); };
  const auto skill_id = [&] { return routed.Argument("id"); };
  try {
    const int version =
        routed.arguments().contains("version") ? VersionNumber(routed.Argument("version")) : 0;
    if (action == nullptr) {
      return BuildJsonResponse(405, json{{"status", "method_not_allowed"}});
    }
    switch (*action) {
      case Action::kList:
        return ok(service_.BuildListPayload(db_path));
      case Action::kCreate:
        return ok(service_.CreateSkill(db_path, body()));
      case Action::kRead:
        return ok(service_.BuildSkillPayload(db_path, skill_id()));
      case Action::kUpdate:
        return ok(service_.UpdateSkill(db_path, skill_id(), body()));
      case Action::kDelete:
        return ok(service_.DeleteSkill(db_path, skill_id(), default_artifacts_root));
      case Action::kCreateGroup:
        return ok(service_.CreateGroup(db_path, body()));
      case Action::kRenameGroup:
        return ok(service_.RenameGroup(db_path, body()));
      case Action::kDeleteGroup:
        return ok(service_.DeleteGroup(db_path, body()));
      case Action::kCreateVersion:
        return ok(service_.CreateVersion(db_path, skill_id(), body()));
      case Action::kReadVersion:
        return ok(service_.BuildVersionPayload(db_path, skill_id(), version));
      case Action::kReadPackage:
        return ok(service_.BuildPackagePayload(db_path, skill_id(), version));
      case Action::kApproveVersion:
        return ok(service_.ApproveVersion(db_path, skill_id(), version, body()));
      case Action::kRevokeVersion:
        return ok(service_.RevokeVersion(db_path, skill_id(), version, body()));
    }
    throw std::logic_error("unknown skills factory action");
  } catch (const std::invalid_argument& error) {
    return Error(400, "bad_request", error.what(), request.path);
  } catch (const SkillsFactoryService::Conflict& error) {
    return Error(409, "conflict", error.what(), request.path);
  } catch (const SkillsFactoryService::NotFound& error) {
    return Error(404, "not_found", error.what(), request.path);
  } catch (const SkillRunnerUnavailable& error) {
    return Error(503, "skill_runner_unavailable", error.what(), request.path);
  } catch (const nlohmann::json::exception& error) {
    return Error(400, "bad_request", error.what(), request.path);
  } catch (const std::exception& error) {
    return Error(500, "internal_error", error.what(), request.path);
  }
}

}  // namespace naim::controller
