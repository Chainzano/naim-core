#pragma once

#include <stdexcept>
#include <string>
#include <vector>

namespace naim::knowledge {

class ClientSyncAccessDenied final : public std::runtime_error {
 public:
  ClientSyncAccessDenied() : std::runtime_error("Client sync access denied") {}
};

// Only the controller creates this context, after account and subject checks.
// HTTP callers cannot establish it without the separate runtime service token.
// A selected knowledge ID grants a read only; it does not grant a write.
struct ClientSyncAccessContext {
  std::string plane_id;
  std::string owner_scope;
  std::vector<std::string> selected_knowledge_ids;
  bool may_read = false;
  bool may_write = false;
  bool may_delete = false;
};

}  // namespace naim::knowledge
