#pragma once

#include <string>
#include <vector>

namespace naim::client {

// What the controller says about a change of a plane before it is saved.
struct PlaneCheck {
  // `detach_data`: the user accepts that a service does not use its stored data
  // after the change.
  bool Permits(bool detach_data) const { return valid && (detach_data || !detaches_data); }

  bool valid = false;
  bool detaches_data = false;
  std::vector<std::string> errors;
  std::vector<std::string> warnings;
};

}  // namespace naim::client
