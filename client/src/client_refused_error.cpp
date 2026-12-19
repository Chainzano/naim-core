#include "naim/client/client_refused_error.h"

#include <string>
#include <utility>

namespace naim::client {

ClientRefusedError::ClientRefusedError(ClientResponse response)
    : std::runtime_error("The controller refused the request (HTTP status " +
                         std::to_string(response.status) + ")."),
      response_(std::move(response)) {}

}  // namespace naim::client
