#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The set-up of a control node without users.
class FirstAdministrator final {
 public:
  explicit FirstAdministrator(naim::ControllerStore& store) : store_(store) {}

  // True while the control node has no user. Both functions below throw when it
  // has one.
  bool IsNeeded() const;

  // For a command on the server, without a browser: makes the administrator with
  // the SSH key. Throws when the key is not a public SSH key. Gives the
  // fingerprint of the key.
  std::string Create(const std::string& username, const std::string& public_key) const;

  // For the Web UI. `registration` is the registrationInfo of a verified
  // WebAuthn registration.
  naim::UserRecord CreateWithPasskey(const std::string& username,
                                     const nlohmann::json& registration) const;

 private:
  naim::ControllerStore& store_;
};

}  // namespace naim::controller
