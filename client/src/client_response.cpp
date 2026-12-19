#include "naim/client/client_response.h"

#include "naim/client/client_transport_error.h"

namespace naim::client {

bool ClientResponse::Succeeded() const { return status >= 200 && status < 300; }

nlohmann::json ClientResponse::Json() const {
  if (body.empty()) {
    return nullptr;
  }
  auto value = nlohmann::json::parse(body, nullptr, false);
  if (value.is_discarded()) {
    throw ClientTransportError("The answer of the controller is not JSON (HTTP status " +
                               std::to_string(status) + ").");
  }
  return value;
}

}  // namespace naim::client
