#pragma once

#include <string_view>

namespace naim {

// The name of an HTTP service of a plane (skills.programs.services).
class PlaneServiceName final {
 public:
  // a-z, 0-9 and '-', at most 63 characters.
  static bool IsValid(std::string_view name);
};

}  // namespace naim
