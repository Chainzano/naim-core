#pragma once

#include <cstddef>

#include "naim/client/client_credentials.h"
#include "naim/client/client_options.h"
#include "naim/client/client_response.h"
#include "naim/client/controller_address.h"
#include "naim/client/http_call.h"

namespace naim::client {

// Sends one request with libcurl. It checks the certificate of an HTTPS
// controller, follows no redirect and uses no proxy of the environment, so
// the credential goes only to the controller. It throws ClientTransportError.
class HttpTransport final {
 public:
  HttpTransport(ControllerAddress address, ClientOptions options);

  ClientResponse Send(const HttpCall& call, const ClientCredentials& credentials) const;

 private:
  // The answer during the transfer.
  struct Transfer {
    ClientResponse response;
    std::size_t limit = 0;
    bool too_large = false;
  };

  static void Initialize();
  static std::size_t ReceiveHeader(char* bytes, std::size_t size, std::size_t count, void* data);
  static std::size_t ReceiveBody(char* bytes, std::size_t size, std::size_t count, void* data);

  ControllerAddress address_;
  ClientOptions options_;
};

}  // namespace naim::client
