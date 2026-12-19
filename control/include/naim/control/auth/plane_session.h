#pragma once

#include <string>

namespace naim::controller {

// A new session for one plane.
struct PlaneSession {
  std::string token;
  std::string plane_name;
  // As in the database.
  std::string expires_at;
  // "ssh": a user of the controller. "secured_ssh": a user of a secured
  // connection.
  std::string kind;
};

}  // namespace naim::controller
