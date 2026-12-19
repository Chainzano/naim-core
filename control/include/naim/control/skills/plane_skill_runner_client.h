#pragma once

#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/settings/controller_node_names.h"
#include "naim/control/skills/skill_runner_client.h"

namespace naim::controller {

// The plane has no skill-runner instance, the runner does not answer, or its
// call cgroups do not work yet. The caller reports a task error; the skill
// version gets no block.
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
PlaneSkillRunResponse RunPlaneSkill(const ControllerNodeNames& nodes, const std::string& db_path,
                                    const std::string& plane, const nlohmann::json& request,
                                    int timeout_ms);

// Sends `request` to POST `path` (/v1/run, /v1/check or /v1/test) of the
// skill-runner service of `plane` on the same route as RunPlaneSkill.
PlaneSkillRunResponse CallPlaneSkillRunner(const ControllerNodeNames& nodes,
                                           const std::string& db_path, const std::string& plane,
                                           const std::string& path, const nlohmann::json& request,
                                           int timeout_ms);

// The SkillsFactory review runner of `plane`: the actions "check" and "test"
// go to the skill runner of the plane. Throws SkillRunnerUnavailable when
// the plane has no runner, the runner is not ready or it does not answer 200.
SkillRunnerCall PlaneSkillRunnerCall(const ControllerNodeNames& nodes, const std::string& db_path,
                                     const std::string& plane);

}  // namespace naim::controller
