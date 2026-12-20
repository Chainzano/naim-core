#pragma once

#include <stdexcept>

namespace naim {

// The request for a plane is wrong, or the plane cannot have the desired state
// of the request. The text is for the caller.
class PlaneRequestRefused final : public std::invalid_argument {
 public:
  using std::invalid_argument::invalid_argument;
};

}  // namespace naim
