#pragma once

#include <stdexcept>
#include <utility>

namespace naim::client {

enum class ClientTransportFailure { Other, Unavailable };

// The controller gave no usable answer. The text contains no credential, no
// address and no part of the answer.
class ClientTransportError final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;

  ClientTransportError(std::string message, ClientTransportFailure failure)
      : std::runtime_error(std::move(message)), failure_(failure) {}

  bool Unavailable() const { return failure_ == ClientTransportFailure::Unavailable; }

 private:
  ClientTransportFailure failure_ = ClientTransportFailure::Other;
};

}  // namespace naim::client
