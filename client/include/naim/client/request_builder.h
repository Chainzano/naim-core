#pragma once

#include <string>
#include <string_view>

#include "naim/client/client_request.h"
#include "naim/client/http_call.h"
#include "naim/operations/operation.h"

namespace naim::client {

// Makes the HTTP request of an operation from the registry. It throws
// ClientRequestError for a request that the route of the operation cannot
// take.
class RequestBuilder final {
 public:
  static HttpCall Build(const ClientRequest& request);

 private:
  static std::string Method(const operations::Operation& operation, const ClientRequest& request);
  static std::string Path(const operations::Operation& operation, const ClientRequest& request);
  static std::string Query(const operations::Operation& operation, const ClientRequest& request);
  // Refuses a body without a necessary field and a body of a GET request. An
  // unknown field passes.
  static std::optional<std::string> Body(const operations::Operation& operation,
                                         const std::string& method,
                                         const ClientRequest& request);
  static std::optional<std::string> Subject(const operations::Operation& operation,
                                            const ClientRequest& request);
  // One part of a path. The controller compares the text of the path and does
  // not decode it, so only the characters that a path cannot have are encoded.
  static std::string PathPart(const operations::Operation& operation, const std::string& name,
                              std::string_view value);
  static std::string Encode(std::string_view text);
  [[noreturn]] static void Refuse(const operations::Operation& operation,
                                  const std::string& reason);
};

}  // namespace naim::client
