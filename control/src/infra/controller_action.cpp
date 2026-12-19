#include "naim/control/infra/controller_action.h"

#include <sstream>

namespace naim::controller {

ControllerActionResult RunControllerActionResult(
    const std::string& action_name,
    const std::function<int(std::ostream&)>& action) {
  std::ostringstream messages;
  const int exit_code = action(messages);
  return ControllerActionResult{action_name, exit_code, messages.str()};
}

nlohmann::json BuildControllerActionPayload(const ControllerActionResult& result) {
  return nlohmann::json{
      {"status", result.exit_code == 0 ? "ok" : "failed"},
      {"action", result.action_name},
      {"exit_code", result.exit_code},
      {"output", result.output},
  };
}

}  // namespace naim::controller
