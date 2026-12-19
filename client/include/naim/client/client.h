#pragma once

#include <string>

#include "naim/client/client_credentials.h"
#include "naim/client/client_options.h"
#include "naim/client/client_request.h"
#include "naim/client/client_response.h"
#include "naim/client/event_handler.h"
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

  // Calls an operation with a stream of events and gives each event to the
  // handler, until the handler ends the stream or the controller closes it
  // after the last event. An answer
  // that is not a stream, for example a refusal, is in the body of the result;
  // the body of a stream is empty. If KeepWaiting ends the call before the
  // answer, the status is 0; if it ends the call during a refusal, the body
  // can be incomplete. Throws ClientTransportError for a stream that ends
  // without the last event of the operation: the connection is lost or the
  // controller stopped. Some streams have no last event, so they always end
  // in this way if the handler does not end them.
  ClientResponse Stream(const ClientRequest& request, EventHandler& handler) const;

 private:
  HttpTransport transport_;
  ClientCredentials credentials_;
};

}  // namespace naim::client
