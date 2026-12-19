#pragma once

#include <string>

#include "naim/client/client_credentials.h"
#include "naim/client/client_options.h"
#include "naim/client/client_request.h"
#include "naim/client/client_response.h"
#include "naim/client/http_transport.h"

namespace naim::client {

// The client of the HTTP API of a controller. The method, the path and the
// necessary fields of a request come from the operation registry. More than
// one thread can use one client.
class Client final {
 public:
  Client(const std::string& address, ClientCredentials credentials, ClientOptions options = {});

  // Gives the answer also when the controller refuses the operation. Throws
  // ClientRequestError before it sends a wrong request, and
  // ClientTransportError when there is no answer.
  ClientResponse Call(const ClientRequest& request) const;

 private:
  HttpTransport transport_;
  ClientCredentials credentials_;
};

}  // namespace naim::client
