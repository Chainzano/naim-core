#include "skills/skills_factory_http_service.h"

#include <cstdlib>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace naim::controller {

namespace {

using nlohmann::json;

constexpr std::string_view kRoot = "/api/v1/skills-factory";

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

// The path parts after /api/v1/skills-factory/.
std::vector<std::string> PathParts(const std::string& path) {
  std::vector<std::string> parts;
  std::size_t start = kRoot.size() + 1;
  while (start <= path.size()) {
    const auto end = path.find('/', start);
    parts.push_back(
        path.substr(start, end == std::string::npos ? std::string::npos : end - start));
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return parts;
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

bool SkillsFactoryHttpService::ShouldHandlePath(const std::string& path) {
  return path == kRoot || path.starts_with(std::string(kRoot) + "/");
}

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
    const HttpRequest& request) const {
  if (!ShouldHandlePath(request.path)) {
    return std::nullopt;
  }
  if (upstream_target_.has_value()) {
    try {
      return ProxyRequest(request);
    } catch (const std::exception&) {
    }
  }
  return HandleRequestLocal(db_path, default_artifacts_root, request);
}

void SkillsFactoryHttpService::RevokeVersion(const std::string& db_path,
                                             const std::string& skill_id, int version,
                                             const std::string& reason) const {
  HttpRequest request;
  request.method = "POST";
  request.path = std::string(kRoot) + "/" + skill_id + "/versions/" + std::to_string(version) +
                 "/revoke";
  request.headers["content-type"] = "application/json";
  request.body = json{{"reason", reason}}.dump();
  const auto response = HandleRequest(db_path, "", request);
  if (!response || response->status_code < 200 || response->status_code >= 300) {
    throw std::runtime_error("the revocation of " + skill_id + " version " +
                             std::to_string(version) + " failed: " +
                             (response ? response->body.substr(0, 300) : std::string("no route")));
  }
}

std::optional<HttpResponse> SkillsFactoryHttpService::HandleRequestLocal(
    const std::string& db_path, const std::string& default_artifacts_root,
    const HttpRequest& request) const {
  const auto& method = request.method;
  const auto body = [&] { return request_support_.ParseJsonRequestBody(request); };
  const auto ok = [](const json& payload) { return BuildJsonResponse(200, payload); };
  const auto not_allowed = [] {
    return BuildJsonResponse(405, json{{"status", "method_not_allowed"}});
  };
  const auto not_found = [] { return BuildJsonResponse(404, json{{"status", "not_found"}}); };
  try {
    if (request.path == kRoot) {
      if (method == "GET") return ok(service_.BuildListPayload(db_path));
      if (method == "POST") return ok(service_.CreateSkill(db_path, body()));
      return not_allowed();
    }
    const auto parts = PathParts(request.path);
    if (parts.size() == 1 && parts[0] == "groups") {
      if (method == "POST") return ok(service_.CreateGroup(db_path, body()));
      return not_allowed();
    }
    if (parts.size() == 2 && parts[0] == "groups" &&
        (parts[1] == "rename" || parts[1] == "delete")) {
      if (method != "POST") return not_allowed();
      return ok(parts[1] == "rename" ? service_.RenameGroup(db_path, body())
                                     : service_.DeleteGroup(db_path, body()));
    }
    if (parts.empty() || parts[0].empty()) return not_found();
    const auto& skill_id = parts[0];
    if (parts.size() == 1) {
      if (method == "GET") return ok(service_.BuildSkillPayload(db_path, skill_id));
      if (method == "PATCH") return ok(service_.UpdateSkill(db_path, skill_id, body()));
      if (method == "DELETE") {
        return ok(service_.DeleteSkill(db_path, skill_id, default_artifacts_root));
      }
      return not_allowed();
    }
    if (parts[1] != "versions") return not_found();
    if (parts.size() == 2) {
      if (method == "POST") return ok(service_.CreateVersion(db_path, skill_id, body()));
      return not_allowed();
    }
    const int version = VersionNumber(parts[2]);
    if (parts.size() == 3) {
      if (method == "GET") return ok(service_.BuildVersionPayload(db_path, skill_id, version));
      return not_allowed();
    }
    if (parts.size() == 4 && parts[3] == "package") {
      if (method == "GET") return ok(service_.BuildPackagePayload(db_path, skill_id, version));
      return not_allowed();
    }
    if (parts.size() == 4 && (parts[3] == "approve" || parts[3] == "revoke")) {
      if (method != "POST") return not_allowed();
      return ok(parts[3] == "approve"
                    ? service_.ApproveVersion(db_path, skill_id, version)
                    : service_.RevokeVersion(db_path, skill_id, version, body()));
    }
    return not_found();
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
