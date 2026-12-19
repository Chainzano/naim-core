#pragma once

#include <string>

namespace naim::controller {

// Who makes a change that the audit log records.
struct AuditActor {
  // 0: a command on the server, without a user.
  int user_id = 0;
  // The address of the request, or "local-cli".
  std::string origin;
  // The ID of the access key that asks for the change. Empty: a person or a
  // command on the server.
  std::string key_id = {};

  static AuditActor LocalCommand() { return {0, "local-cli"}; }
};

}  // namespace naim::controller
