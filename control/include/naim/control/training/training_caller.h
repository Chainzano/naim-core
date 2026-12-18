#pragma once

#include <optional>
#include <string>

#include "naim/control/auth/auth_credentials.h"

namespace naim::controller {

// The identity of the caller of a Training operation: the credentials of a
// request, or a named component of the controller (for example the workflow
// pump). A component must give its name; there is no caller without an
// identity.
class TrainingCaller final {
 public:
  static TrainingCaller Request(AuthCredentials credentials);
  static TrainingCaller Component(std::string name);

  // The credentials of a request caller; nothing for a component.
  const std::optional<AuthCredentials>& credentials() const;
  // The name of a component caller; empty for a request caller.
  const std::string& component() const;

 private:
  TrainingCaller(std::optional<AuthCredentials> credentials, std::string component);

  std::optional<AuthCredentials> credentials_;
  std::string component_;
};

}  // namespace naim::controller
