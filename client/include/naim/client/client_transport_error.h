#pragma once

#include <stdexcept>

namespace naim::client {

// The controller gave no usable answer. The text contains no credential, no
// address and no part of the answer.
class ClientTransportError final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

}  // namespace naim::client
