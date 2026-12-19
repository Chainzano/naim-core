#pragma once

#include <stdexcept>

#include "naim/client/client_response.h"

namespace naim::client {

// The controller refused one request of a command with several requests. The
// text contains only the HTTP status.
class ClientRefusedError final : public std::runtime_error {
 public:
  explicit ClientRefusedError(ClientResponse response);

  const ClientResponse& Response() const { return response_; }

 private:
  ClientResponse response_;
};

}  // namespace naim::client
