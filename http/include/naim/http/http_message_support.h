#pragma once

#include <exception>
#include <map>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Shared helpers of the controller HTTP messages.
class HttpMessageSupport final {
 public:
  // A JSON response. The payload gets "api_version" and the path and method
  // of the current request (ControllerRequestContext). An error payload
  // (status 400 or more) gets the "error" object; a 5xx error hides its
  // message from the client and writes it to stderr.
  static HttpResponse BuildJsonResponse(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers = {});
  // The value of a query parameter, or nothing when it is missing or empty.
  static std::optional<std::string> FindQueryString(const HttpRequest& request,
                                                    const std::string& key);
  // Throws std::invalid_argument or std::out_of_range for a value that is
  // not a number.
  static std::optional<int> FindQueryInt(const HttpRequest& request, const std::string& key);
  // The JSON body; an empty body is an empty object. Throws InvalidJsonBody.
  static nlohmann::json ParseJsonBody(const HttpRequest& request);
  // The answer for an error that a handler does not expect: 400 for
  // InvalidJsonBody, 500 for any other error.
  static HttpResponse BuildFailureResponse(const HttpRequest& request,
                                           const std::exception& error);
};

}  // namespace naim::controller
