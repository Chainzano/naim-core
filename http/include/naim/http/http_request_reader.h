#pragma once

#include <optional>
#include <string>

#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Reads the caller data of an HTTP request: headers, cookies, the bearer
// token, and the origin, scheme and address of the caller.
// The x-forwarded-* headers count only when NAIM_TRUST_PROXY_HEADERS is set
// and the request comes from a trusted proxy address.
class HttpRequestReader final {
 public:
  // Header names are lower case.
  static std::optional<std::string> Header(const HttpRequest& request, const std::string& key);
  static std::optional<std::string> Cookie(const HttpRequest& request, const std::string& name);
  // The token of an "Authorization: Bearer" header.
  static std::optional<std::string> BearerToken(const HttpRequest& request);

  // The host name of the request, in lower case and without the port, if it is
  // a name of this controller: the host of NAIM_WEBAUTHN_ORIGIN, or a loopback
  // name in a direct request of this computer. A caller can send each other name.
  static std::optional<std::string> OwnHostName(const HttpRequest& request);
  static std::string WebAuthnRpId(const HttpRequest& request);
  static std::string WebAuthnOrigin(const HttpRequest& request);
  // The naim.sid cookie headers. `public_base_path` is the public base path
  // of the controller ("" for "/").
  static std::string SessionCookieHeader(const std::string& token,
                                         const HttpRequest& request,
                                         const std::string& public_base_path);
  static std::string ClearSessionCookieHeader(const HttpRequest& request,
                                              const std::string& public_base_path);
  static bool IsSecureTransport(const HttpRequest& request);
  static std::string RemoteAddress(const HttpRequest& request);

 private:
  static bool IsLoopbackAddress(const std::string& address);
  static bool IsTrustedProxyAddress(const std::string& address);
  static std::string HostHeader(const HttpRequest& request);
  static std::string Scheme(const HttpRequest& request);
  static std::string HostWithoutPort(const std::string& host_header);
  static std::string Trim(const std::string& value);
  static std::string Lowercase(std::string value);
  static std::optional<std::string> EnvString(const char* key);
};

}  // namespace naim::controller
