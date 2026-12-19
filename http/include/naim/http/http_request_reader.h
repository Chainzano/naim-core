#pragma once

#include <optional>
#include <string>

#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Reads the headers, the cookies and the bearer token of an HTTP request.
// PublicAddress reads the origin, the scheme and the address of the caller.
class HttpRequestReader final {
 public:
  // Header names are lower case.
  static std::optional<std::string> Header(const HttpRequest& request, const std::string& key);
  static std::optional<std::string> Cookie(const HttpRequest& request, const std::string& name);
  // The token of an "Authorization: Bearer" header.
  static std::optional<std::string> BearerToken(const HttpRequest& request);

  static std::string Trim(const std::string& value);
  static std::string Lowercase(std::string value);
};

}  // namespace naim::controller
