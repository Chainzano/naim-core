#pragma once

#include <string>

namespace naim::controller {

// The public address of the control node and its sign-in with a passkey.
struct SignInSettings {
  // Empty: the host of the request.
  std::string rp_id;
  std::string rp_name = "naim-node";
  // For example "https://naim.example". Empty: the address of the request.
  std::string origin;
  // The path of the session cookie.
  std::string base_path = "/";
  // Believe the address and the protocol that a proxy in a private network sends.
  bool trust_proxy_headers = false;
};

}  // namespace naim::controller
