#pragma once

#include <optional>
#include <string>
#include <utility>

namespace naim::client {

// The credential of the caller. It goes only into one header of a request. The
// functions throw ClientRequestError, without the value, if it cannot be a
// header.
class ClientCredentials final {
 public:
  // No credential, for a public operation.
  ClientCredentials() = default;

  static ClientCredentials AccessKey(const std::string& key);
  static ClientCredentials SessionToken(const std::string& token);
  static ClientCredentials Cookie(const std::string& cookie);
  // The first variable with a value: NAIM_CONTROLLER_SESSION_TOKEN,
  // NAIM_CONTROLLER_TOKEN (a session token), NAIM_CONTROLLER_BEARER_TOKEN (an
  // access key), NAIM_CONTROLLER_COOKIE. A line end after the value is removed.
  static ClientCredentials FromEnvironment();

  // The name and the value of the header.
  const std::optional<std::pair<std::string, std::string>>& Header() const;

 private:
  ClientCredentials(const std::string& name, const std::string& prefix, const std::string& value);

  std::optional<std::pair<std::string, std::string>> header_;
};

}  // namespace naim::client
