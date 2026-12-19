#pragma once

#include <string>

namespace naim::controller {

// Who asks for a session of a plane.
struct SignInCaller {
  // The address for the log of the sign-ins.
  std::string address;
  // true: the request came over TLS.
  bool secure_transport = false;
};

}  // namespace naim::controller
