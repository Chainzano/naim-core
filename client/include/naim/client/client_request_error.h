#pragma once

#include <stdexcept>

namespace naim::client {

// The client did not send the request, because it is not correct. The text
// contains no credential.
class ClientRequestError final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

}  // namespace naim::client
