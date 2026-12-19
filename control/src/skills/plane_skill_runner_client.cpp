#include "naim/control/skills/plane_skill_runner_client.h"

#include <stdexcept>
#include <utility>
#include <vector>

#include "naim/control/skills/plane_skills_target_resolver.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

namespace {

// Package tests run in the sandbox for up to 30 seconds. The rest covers
// the start of the sandbox and the transfer of the packages.
constexpr int kReviewTimeoutMs = 90000;

}  // namespace

PlaneSkillRunResponse RunPlaneSkill(const ControllerNodeNames& nodes, const std::string& db_path,
                                    const std::string& plane, const nlohmann::json& request,
                                    int timeout_ms) {
  return CallPlaneSkillRunner(nodes, db_path, plane, "/v1/run", request, timeout_ms);
}

PlaneSkillRunResponse CallPlaneSkillRunner(const ControllerNodeNames& nodes,
                                           const std::string& db_path, const std::string& plane,
                                           const std::string& path,
                                           const nlohmann::json& request, int timeout_ms) {
  std::optional<std::string> token;
  std::optional<ControllerEndpointTarget> target;
  {
    ControllerStore store(db_path);
    store.Initialize();
    const auto desired_state = store.LoadDesiredState(plane);
    if (desired_state.has_value()) {
      target = PlaneSkillsTargetResolver::ResolvePlaneLocalTarget(
          *desired_state, nodes, InstanceRole::SkillRunner);
    }
    token = store.LoadPlaneRuntimeToken(plane);
  }
  if (!target.has_value()) {
    throw PlaneSkillRunnerUnavailable("the plane has no skill runner");
  }
  if (!token.has_value()) {
    throw PlaneSkillRunnerUnavailable("the skill runner of the plane has no runtime token yet");
  }
  // Through the hostd proxy, hostd adds the token from its applied plane
  // state, so the token is not written into the assignment.
  std::vector<std::pair<std::string, std::string>> headers = {
      {"Content-Type", "application/json"}};
  if (!target->route_via_hostd_proxy) {
    headers.emplace_back("Authorization", "Bearer " + *token);
  }
  HttpResponse response;
  try {
    response = PlaneSkillsTargetResolver::SendPlaneLocalRequest(
        db_path, plane, *target, "POST", path, request.dump(), headers, timeout_ms,
        "skill-runner").AsAnswer();
  } catch (const std::exception& error) {
    throw PlaneSkillRunnerUnavailable(std::string("the skill runner did not answer: ") +
                                      error.what());
  }
  auto body = nlohmann::json::parse(response.body, nullptr, false);
  if (!body.is_object()) {
    throw PlaneSkillRunnerUnavailable("the skill runner sent an invalid response");
  }
  // Errors of the hostd proxy route, not answers of the runner.
  if (body.value("code", std::string()).starts_with("skills_runtime_proxy_")) {
    throw PlaneSkillRunnerUnavailable(body.value("message", std::string("proxy error")));
  }
  if (response.status_code == 401 ||
      (response.status_code == 503 && body.value("error", std::string()) == "cgroup_unavailable")) {
    throw PlaneSkillRunnerUnavailable("the skill runner is not ready: " +
                                      body.value("error", std::string("unauthorized")));
  }
  return {response.status_code, std::move(body)};
}

SkillRunnerCall PlaneSkillRunnerCall(const ControllerNodeNames& nodes, const std::string& db_path,
                                     const std::string& plane) {
  return [&nodes, db_path, plane](const std::string& action, const nlohmann::json& request) {
    if (action != "check" && action != "test") {
      throw std::invalid_argument("unknown skill runner action " + action);
    }
    PlaneSkillRunResponse response;
    try {
      response = CallPlaneSkillRunner(nodes, db_path, plane, "/v1/" + action, request,
                                      kReviewTimeoutMs);
    } catch (const PlaneSkillRunnerUnavailable& error) {
      throw SkillRunnerUnavailable(error.what());
    }
    if (response.status_code != 200) {
      throw SkillRunnerUnavailable("the skill runner of plane '" + plane +
                                   "' failed with HTTP " +
                                   std::to_string(response.status_code) + ": " +
                                   response.body.dump().substr(0, 300));
    }
    return std::move(response.body);
  };
}

}  // namespace naim::controller
