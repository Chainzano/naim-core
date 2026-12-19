#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace naim::client {

// The desired state of a plane at the time of a request.
struct PlaneState {
  std::string plane;
  int generation = 0;
  nlohmann::json desired_state;
};

}  // namespace naim::client
