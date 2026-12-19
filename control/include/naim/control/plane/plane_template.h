#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

// The desired state that an editor starts a new plane with.
class PlaneTemplate final {
 public:
  // `desired_state_v2` and `missing`: JSON pointers of the fields that have no
  // default. The plane is not valid before they have a value. Empty for an
  // unknown plane mode.
  static std::optional<nlohmann::json> Of(const std::string& plane_mode);
};

}  // namespace naim::controller
