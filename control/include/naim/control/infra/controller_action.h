#pragma once

#include <functional>
#include <ostream>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

struct ControllerActionResult {
  std::string action_name;
  int exit_code = 0;
  std::string output;
};

// Runs an action and returns its exit code with the text that it writes to its
// stream. Each call has its own stream, so actions can run at the same time.
ControllerActionResult RunControllerActionResult(
    const std::string& action_name,
    const std::function<int(std::ostream&)>& action);

nlohmann::json BuildControllerActionPayload(const ControllerActionResult& result);

}  // namespace naim::controller
