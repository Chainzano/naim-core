#include "naim/control/skills/skill_runner_client.h"

#include <cstdlib>
#include <stdexcept>

#include "naim/http/controller_http_transport.h"

namespace naim::controller {

namespace {

// Package tests run in the sandbox for up to 30 seconds. The rest covers
// the start of the sandbox and the transfer of the packages.
constexpr int kRunnerTimeoutMs = 90000;
constexpr std::size_t kRunnerResponseLimit = 1024 * 1024;

std::string Environment(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? "" : value;
}

}  // namespace

SkillRunnerCall SkillRunnerFromEnvironment() {
  return [](const std::string& action, const nlohmann::json& request) {
    if (action != "check" && action != "test") {
      throw std::invalid_argument("unknown skill runner action " + action);
    }
    const auto url = Environment("NAIM_SKILL_RUNNER_URL");
    const auto token = Environment("NAIM_SKILL_RUNNER_TOKEN");
    if (url.empty() || token.empty()) {
      throw SkillRunnerUnavailable(
          "the skill runner is not configured: set NAIM_SKILL_RUNNER_URL and "
          "NAIM_SKILL_RUNNER_TOKEN for the controller");
    }
    HttpResponse response;
    try {
      response = SendControllerHttpRequest(
          ParseControllerEndpointTarget(url), "POST", "/v1/" + action, request.dump(),
          {{"Content-Type", "application/json"}, {"Authorization", "Bearer " + token}},
          kRunnerTimeoutMs, ControllerHttpBufferPolicy{false, kRunnerResponseLimit});
    } catch (const std::exception& error) {
      throw SkillRunnerUnavailable(std::string("the skill runner did not answer: ") +
                                   error.what());
    }
    const auto body = nlohmann::json::parse(response.body, nullptr, false);
    if (response.status_code != 200 || !body.is_object()) {
      throw SkillRunnerUnavailable("the skill runner failed with HTTP " +
                                   std::to_string(response.status_code) + ": " +
                                   response.body.substr(0, 300));
    }
    return body;
  };
}

}  // namespace naim::controller
