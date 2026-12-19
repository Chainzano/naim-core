#include "naim/api/mcp/mcp_request_claim.h"

#include <exception>
#include <iostream>
#include <utility>

namespace naim::controller {

McpRequestClaim::McpRequestClaim(McpKeys& keys, std::string key_id, std::string request_id)
    : keys_(keys), key_id_(std::move(key_id)), request_id_(std::move(request_id)) {}

McpRequestClaim::~McpRequestClaim() {
  if (!active_) {
    return;
  }
  try {
    keys_.ReleaseRequest(key_id_, request_id_);
  } catch (const std::exception& error) {
    std::cerr << "mcp: cannot release the claim of a request: " << error.what() << "\n";
  }
}

}  // namespace naim::controller
