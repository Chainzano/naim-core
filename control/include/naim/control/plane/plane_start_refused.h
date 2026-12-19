#pragma once

#include <stdexcept>

namespace naim::controller {

// A restart stopped the plane, and then the plane could not start. The plane
// is stopped.
class PlaneStartRefused final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

}  // namespace naim::controller
