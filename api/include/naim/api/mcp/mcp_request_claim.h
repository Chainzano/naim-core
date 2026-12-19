#pragma once

#include <string>

#include "naim/control/auth/mcp_keys.h"

namespace naim::controller {

// The claim of a request_id during its change. An exception or a server error
// leaves no result, so the end of this object releases the claim, and a retry
// with the same request_id does the change.
class McpRequestClaim final {
 public:
  McpRequestClaim(McpKeys& keys, std::string key_id, std::string request_id);
  ~McpRequestClaim();
  McpRequestClaim(const McpRequestClaim&) = delete;
  McpRequestClaim& operator=(const McpRequestClaim&) = delete;

  void Keep() { active_ = false; }

 private:
  McpKeys& keys_;
  std::string key_id_;
  std::string request_id_;
  bool active_ = true;
};

}  // namespace naim::controller
