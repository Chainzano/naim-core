#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The SSH keys with which a user signs in.
class UserSshKeys final {
 public:
  explicit UserSshKeys(naim::ControllerStore& store);

  // Makes the record of a key and does not save it. Throws if the text is not a
  // public SSH key.
  static naim::UserSshKeyRecord Make(const std::string& label, const std::string& public_key);

  // The keys that are not revoked.
  nlohmann::json List(int user_id) const;
  nlohmann::json Add(int user_id, naim::UserSshKeyRecord key);
  // Also ends all sessions of naim-cli of the user, because a session does not
  // name its key.
  ServiceResult Revoke(int user_id, int key_id);

 private:
  naim::ControllerStore& store_;
};

}  // namespace naim::controller
