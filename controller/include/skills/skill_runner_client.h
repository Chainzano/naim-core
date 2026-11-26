#pragma once

#include <functional>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

// The skill runner is not configured or did not answer. The HTTP API
// answers 503; the version under review stays a draft.
class SkillRunnerUnavailable final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Sends one request to the skill runner service (runtime/skill-runner):
// action "check" or "test", and the request body. Returns the response body.
// Throws SkillRunnerUnavailable when the service is not configured or fails.
using SkillRunnerCall =
    std::function<nlohmann::json(const std::string& action, const nlohmann::json& request)>;

// The service address and token come from NAIM_SKILL_RUNNER_URL and
// NAIM_SKILL_RUNNER_TOKEN of the controller process.
SkillRunnerCall SkillRunnerFromEnvironment();

}  // namespace naim::controller
