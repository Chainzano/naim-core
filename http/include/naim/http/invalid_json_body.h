#pragma once

#include <stdexcept>

namespace naim::controller {

// The body of a request is not JSON. This is an error of the caller, also in
// a handler that answers 500 for every other error.
class InvalidJsonBody final : public std::invalid_argument {
 public:
  InvalidJsonBody();
};

}  // namespace naim::controller
