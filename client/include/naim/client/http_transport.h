#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <stop_token>

#include "naim/client/client_credentials.h"
#include "naim/client/client_options.h"
#include "naim/client/client_response.h"
#include "naim/client/controller_address.h"
#include "naim/client/event_handler.h"
#include "naim/client/event_stream_parser.h"
#include "naim/client/http_call.h"

namespace naim::client {

// Sends one request with libcurl. It checks the certificate of an HTTPS
// controller, follows no redirect and uses no proxy of the environment, so
// the credential goes only to the controller. It throws ClientTransportError.
class HttpTransport final {
 public:
  HttpTransport(ControllerAddress address, ClientOptions options);

  ClientResponse Send(const HttpCall& call, const ClientCredentials& credentials) const;
  // Gives the events of a successful answer to the handler. See Client::Stream.
  ClientResponse Stream(const HttpCall& call, const ClientCredentials& credentials,
                        EventHandler& handler) const;

 private:
  // The answer during the transfer.
  struct Transfer {
    std::size_t limit = 0;
    // nullptr: the request is not for a stream.
    EventHandler* handler = nullptr;
    std::chrono::milliseconds idle_timeout{0};
    std::stop_token stop = {};
    std::string last_event = {};
    ClientResponse response = {};
    // Empty: the answer is not a stream, or not yet.
    std::optional<EventStreamParser> events = std::nullopt;
    std::chrono::steady_clock::time_point last_byte = std::chrono::steady_clock::now();
    // The handler ended the stream, or the controller keeps a complete stream
    // open.
    bool ended = false;
    // libcurl is C code, so an exception of a callback waits here.
    std::exception_ptr error = nullptr;
    std::int64_t uploaded = 0;
  };

  static void Initialize();
  // true: the last event of the stream came.
  static bool Complete(const Transfer& transfer);
  ClientResponse Perform(const HttpCall& call, const ClientCredentials& credentials,
                         Transfer transfer) const;
  static std::size_t ReceiveHeader(char* bytes, std::size_t size, std::size_t count, void* data);
  static std::size_t ReceiveBody(char* bytes, std::size_t size, std::size_t count, void* data);
  // libcurl calls it during the transfer, also when no byte comes.
  static int CheckProgress(void* data, std::int64_t, std::int64_t, std::int64_t, std::int64_t);

  ControllerAddress address_;
  ClientOptions options_;
};

}  // namespace naim::client
