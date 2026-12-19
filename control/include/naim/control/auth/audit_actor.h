#pragma once

#include <string>
#include <utility>

#include <nlohmann/json.hpp>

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

  // The detail of an event as text, with the ID of the access key if there is one.
  std::string Detail(nlohmann::json detail) const {
    if (!key_id.empty()) {
      detail["actor_key_id"] = key_id;
    }
    return detail.dump();
  }
};

}  // namespace naim::controller
