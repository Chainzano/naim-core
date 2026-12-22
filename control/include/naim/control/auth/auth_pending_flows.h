#pragma once

#include <string>

namespace naim::controller {

// flow_kind is bootstrap, login, register (a new user) or recover (a new
// passkey for an existing user).
struct PendingWebAuthnFlow {
  std::string flow_id;
  std::string flow_kind;
  std::string username;
  std::string invite_token_hash;
  int user_id = 0;
  std::string challenge;
  std::string rp_id;
  std::string origin;
  std::string expires_at;
};

struct PendingSshChallenge {
  std::string challenge_id;
  // true: for a session of naim-cli. It has no plane.
  bool cli = false;
  std::string registration_hash;
  std::string registration_key;
  std::string registration_host;
  std::string registration_store;
  int user_id = 0;
  int ssh_key_id = 0;
  std::string secured_user_id;
  bool secured_connection = false;
  std::string username;
  std::string plane_name;
  std::string fingerprint;
  std::string challenge_token;
  std::string message;
  std::string expires_at;
};

}  // namespace naim::controller
