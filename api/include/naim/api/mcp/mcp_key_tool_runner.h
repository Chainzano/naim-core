#pragma once

#include <nlohmann/json.hpp>
#include <string>

#include "naim/api/mcp/mcp_tool_calls.h"
#include "naim/api/mcp/mcp_tool_runner.h"

namespace naim::controller {

// Runs the tools in this controller for one access key. It reads the key before
// each call: a change of the key ends the remaining calls of a batch.
class McpKeyToolRunner final : public McpToolRunner {
 public:
  McpKeyToolRunner(McpToolCalls& calls, std::string secret, std::string remote_address);

  nlohmann::json Run(const std::string& tool, const nlohmann::json& arguments) override;

 private:
  McpToolCalls& calls_;
  std::string secret_;
  std::string remote_address_;
};

}  // namespace naim::controller
