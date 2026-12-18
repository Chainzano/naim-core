#include "naim/control/office/plane_office_service.h"

#include <algorithm>
#include <exception>
#include <set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"
#include "naim/control/skills/plane_skills_target_resolver.h"

namespace naim::controller {

namespace {

using nlohmann::json;

// The event stream of the office holds a request for at most 25 seconds.
constexpr int kOfficeRequestTimeoutMs = 35000;

HttpResponse JsonResponse(int status_code, const std::string& code, const std::string& message) {
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.headers["Content-Type"] = response.content_type;
  response.body = json{{"status", "error"},
                       {"error", {{"code", code}, {"message", message}}},
                       {"message", message}}
                      .dump();
  return response;
}

bool IsSafeToken(const std::string& value, std::size_t max_size, bool allow_slash) {
  return !value.empty() && value.size() <= max_size &&
         std::all_of(value.begin(), value.end(), [&](char ch) {
           return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' ||
                  (allow_slash && ch == '/');
         });
}

}  // namespace

std::optional<std::string> PlaneOfficeService::BuildUpstreamPath(
    const std::string& path_suffix,
    const std::map<std::string, std::string>& query,
    bool allow_wait) {
  static const std::set<std::string> kQueryKeys{"after", "wait_ms", "limit", "all", "state"};
  std::string path = "/v1/office";
  if (!path_suffix.empty() && path_suffix != "/") {
    if (path_suffix.front() != '/' || !IsSafeToken(path_suffix, 128, true) ||
        path_suffix.find("//") != std::string::npos) {
      return std::nullopt;
    }
    path += path_suffix;
  }
  std::string separator = "?";
  for (const auto& [key, value] : query) {
    if (!kQueryKeys.contains(key) || !IsSafeToken(value, 32, false)) {
      return std::nullopt;
    }
    if (key == "wait_ms" && !allow_wait) {
      continue;
    }
    path += separator + key + "=" + value;
    separator = "&";
  }
  return path;
}

namespace {
constexpr std::size_t kMaxDeciderChars = 128;
}  // namespace

bool PlaneOfficeService::IsApprovalDecision(const std::string& method,
                                            const std::string& path_suffix) {
  static const std::string kPrefix = "/approvals/";
  // The office ignores a slash at the end of a path.
  auto path = path_suffix;
  while (path.size() > kPrefix.size() && path.ends_with('/')) {
    path.pop_back();
  }
  return method == "POST" && path.starts_with(kPrefix) && path.size() > kPrefix.size() &&
         path.find('/', kPrefix.size()) == std::string::npos;
}

std::string PlaneOfficeService::DeciderOf(const naim::UserRecord& user,
                                          const naim::AuthSessionRecord& session) {
  if (session.session_kind == "service" && !session.principal_id.empty()) {
    // The office keeps at most 128 characters.
    return ("service:" + session.principal_id).substr(0, kMaxDeciderChars);
  }
  if (session.session_kind != "secured_ssh" && user.id > 0) {
    return "user:" + std::to_string(user.id);
  }
  return {};
}

HttpResponse PlaneOfficeService::Proxy(const std::string& db_path,
                                       const std::string& plane_name,
                                       const HttpRequest& request,
                                       const std::string& path_suffix,
                                       const std::string& decided_by) const {
  if (request.method != "GET" && request.method != "POST") {
    return JsonResponse(405, "method_not_allowed", "the office accepts only GET and POST");
  }
  if (!BuildUpstreamPath(path_suffix, request.query_params).has_value()) {
    return JsonResponse(400, "invalid_office_request", "the office path or query is not valid");
  }
  std::optional<ControllerEndpointTarget> target;
  std::optional<std::string> token;
  {
    ControllerStore store(db_path);
    store.Initialize();
    const auto desired_state = store.LoadDesiredState(plane_name);
    if (!desired_state.has_value()) {
      return JsonResponse(404, "plane_not_found", "plane '" + plane_name + "' not found");
    }
    target = PlaneSkillsTargetResolver::ResolvePlaneLocalTarget(*desired_state,
                                                                InstanceRole::Office);
    token = store.LoadPlaneRuntimeToken(plane_name);
  }
  if (!target.has_value()) {
    return JsonResponse(404, "office_disabled", "the plane has no office");
  }
  if (!token.has_value()) {
    return JsonResponse(503, "office_not_ready", "the office of the plane has no runtime token yet");
  }
  const auto upstream_path =
      BuildUpstreamPath(path_suffix, request.query_params, !target->route_via_hostd_proxy);
  std::vector<std::pair<std::string, std::string>> headers = {
      {"Content-Type", "application/json"}};
  // Through the hostd proxy, hostd adds the token from its applied plane
  // state, so the token is not written into the assignment.
  if (!target->route_via_hostd_proxy) {
    headers.emplace_back("Authorization", "Bearer " + *token);
  }
  std::string body = request.body;
  if (IsApprovalDecision(request.method, path_suffix)) {
    auto decision = nlohmann::json::parse(request.body, nullptr, false);
    if (decision.is_object()) {
      if (decided_by.empty()) {
        decision.erase("decided_by");
      } else {
        decision["decided_by"] = decided_by;
      }
      body = decision.dump();
    }
  }
  try {
    return PlaneSkillsTargetResolver::SendPlaneLocalRequest(
        db_path, plane_name, *target, request.method, *upstream_path, body, headers,
        kOfficeRequestTimeoutMs, "office");
  } catch (const std::exception& error) {
    return JsonResponse(503, "office_unavailable",
                        std::string("the office did not answer: ") + error.what());
  }
}

std::string PlaneOfficeService::ErrorCode(const HttpResponse& response) {
  const auto body = json::parse(response.body, nullptr, false);
  if (!body.is_object() || !body.contains("error")) {
    return "";
  }
  const auto& error = body.at("error");
  if (error.is_string()) {
    return error.get<std::string>();
  }
  if (error.is_object()) {
    return error.value("code", std::string());
  }
  return "";
}

}  // namespace naim::controller
