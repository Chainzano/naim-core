#pragma once

#include <string>

namespace naim {

// Set only by the in-process MCP dispatcher, never by HTTP headers or JSON.
struct McpRequestIdentity {
  int owner_user_id = 0;
  std::string key_id;
  bool read_only = false;
};

}  // namespace naim
