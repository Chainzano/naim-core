#pragma once

#include <string>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The set-up of a control node without a browser.
class FirstAdministrator final {
 public:
  explicit FirstAdministrator(naim::ControllerStore& store) : store_(store) {}

  // Makes the administrator with the SSH key. Throws when the control node
  // already has a user, or when the key is not a public SSH key. Gives the
  // fingerprint of the key.
  std::string Create(const std::string& username, const std::string& public_key) const;

 private:
  naim::ControllerStore& store_;
};

}  // namespace naim::controller
