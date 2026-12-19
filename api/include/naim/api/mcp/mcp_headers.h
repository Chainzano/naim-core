#pragma once

#include <optional>
#include <string>

namespace naim::controller {

// The headers of an HTTP request that repeat fields of the MCP message.
struct McpHeaders {
  // MCP-Protocol-Version
  std::optional<std::string> version = std::nullopt;
  // Mcp-Method
  std::optional<std::string> method = std::nullopt;
  // Mcp-Name
  std::optional<std::string> name = std::nullopt;
};

}  // namespace naim::controller
