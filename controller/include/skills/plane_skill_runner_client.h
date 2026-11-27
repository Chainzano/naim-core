#pragma once

#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

// The plane has no skill-runner instance, the runner does not answer, or its
// call cgroups do not work yet. The caller reports a task error; the skill
// version is not revoked.
class PlaneSkillRunnerUnavailable final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

struct PlaneSkillRunResponse {
  int status_code = 0;
  nlohmann::json body;
};

// Sends `request` to POST /v1/run of the skill-runner service of `plane`
// (runtime/skill-runner/naim_skill_runner/server.py) with the plane runtime
// token. A runner on another node is reached through the hostd runtime proxy
// of that node; hostd adds the token there from its applied plane state. Returns the HTTP status and the JSON body of the runner:
// 200 (the call outcome with `progress`), 400 (invalid request) or 503
// `busy`. Throws PlaneSkillRunnerUnavailable when the plane has no runner
// instance or the runner is not ready.
PlaneSkillRunResponse RunPlaneSkill(const std::string& db_path, const std::string& plane,
                                    const nlohmann::json& request, int timeout_ms);

}  // namespace naim::controller
