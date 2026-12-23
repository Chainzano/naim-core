#pragma once

#include <optional>
#include <string>

#include "naim/http/controller_http_types.h"
#include "naim/http/sign_in_settings.h"

namespace naim::controller {

// The address under which a caller sees the control node, and the address of
// the caller.
class PublicAddress final {
 public:
  explicit PublicAddress(SignInSettings settings);

  // The host name of the request, in lower case and without the port, if it is
  // a name of this controller: the host of the configured origin, or a loopback
  // name in a direct request of this computer. A caller can send each other name.
  std::optional<std::string> OwnHostName(const HttpRequest& request) const;
  std::string WebAuthnRpId(const HttpRequest& request) const;
  const std::string& WebAuthnRpName() const { return settings_.rp_name; }
  std::string WebAuthnOrigin(const HttpRequest& request) const;
  // Empty when the settings have no origin.
  const std::string& ConfiguredOrigin() const { return settings_.origin; }
  // The naim.sid cookie headers.
  std::string SessionCookieHeader(const std::string& token, const HttpRequest& request) const;
  std::string ClearSessionCookieHeader(const HttpRequest& request) const;
  // Check the socket peer and local Host without trusting proxy headers.
  static bool IsDirectLoopbackRequest(const HttpRequest& request);
  bool IsSecureTransport(const HttpRequest& request) const;
  // The address of the client. Behind a trusted proxy, this is the last entry of
  // X-Forwarded-For: the one that the proxy itself added.
  std::string RemoteAddress(const HttpRequest& request) const;

 private:
  static std::string CookiePath(const std::string& base_path);
  static bool IsLoopbackAddress(const std::string& address);
  bool IsTrustedProxyAddress(const std::string& address) const;
  std::string HostHeader(const HttpRequest& request) const;
  std::string Scheme(const HttpRequest& request) const;
  static std::string HostWithoutPort(const std::string& host_header);

  SignInSettings settings_;
  std::string cookie_path_;
};

}  // namespace naim::controller
