#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace naim::controller {

// Runs a tool for McpProtocol.
class McpToolRunner {
 public:
  virtual ~McpToolRunner() = default;

  // The arguments agree with the schema of the tool. The answer has "content",
  // "structuredContent" and "isError". The text of an exception goes to the
  // client.
  virtual nlohmann::json Run(const std::string& tool, const nlohmann::json& arguments) = 0;
};

}  // namespace naim::controller
