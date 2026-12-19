#include "naim/api/mcp/mcp_request_limit.h"

namespace naim::controller {

McpRequestLimit::McpRequestLimit(const std::size_t limit) : limit_(limit) {}

McpRequestLimit::Place McpRequestLimit::Enter(const std::string& name) {
  const std::lock_guard lock(mutex_);
  auto& active = active_[name];
  if (active >= limit_) {
    return nullptr;
  }
  ++active;
  return Place(this, [this, name](void*) { Leave(name); });
}

void McpRequestLimit::Leave(const std::string& name) {
  const std::lock_guard lock(mutex_);
  const auto active = active_.find(name);
  if (--active->second == 0) {
    active_.erase(active);
  }
}

}  // namespace naim::controller
