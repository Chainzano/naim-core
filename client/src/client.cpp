#include "naim/client/client.h"

#include <utility>

#include "naim/client/client_request_error.h"
#include "naim/client/request_builder.h"
#include "naim/operations/operation_registry.h"

namespace naim::client {

Client::Client(const std::string& address, ClientCredentials credentials, ClientOptions options)
    : transport_(ControllerAddress(address), std::move(options)),
      credentials_(std::move(credentials)) {}

ClientResponse Client::Call(const ClientRequest& request) const {
  const auto call = RequestBuilder::Build(request);
  if (operations::OperationRegistry::Find(request.operation)->stream) {
    throw ClientRequestError(request.operation + ": the answer is a stream of events.");
  }
  return transport_.Send(call, credentials_);
}

ClientResponse Client::Stream(const ClientRequest& request, EventHandler& handler) const {
  const auto call = RequestBuilder::Build(request);
  if (!operations::OperationRegistry::Find(request.operation)->stream) {
    throw ClientRequestError(request.operation + ": the answer is not a stream of events.");
  }
  return transport_.Stream(call, credentials_, handler);
}

}  // namespace naim::client
