#pragma once

#include <nlohmann/json.hpp>
#include <string>

#include "naim/client/client_options.h"
#include "naim/client/client_response.h"
#include "naim/client/controller_address.h"
#include "naim/client/http_transport.h"
#include "naim/client/ssh_signer.h"

namespace naim::client {

// Enrolls an SSH key by invitation and opens personal controller sessions.
class SignIn final {
 public:
  explicit SignIn(const std::string& address, ClientOptions options = {});

  // Gives the answer of the controller, also when it refuses the user. A
  // successful answer has "token", "expires_at" and "user". Throws
  // ClientRequestError if the message of the controller is not for this
  // address and this user, and ClientTransportError when there is no answer.
  ClientResponse Run(const std::string& username, SshSigner& signer) const;

  ClientResponse Register(const std::string& username, const std::string& invite_token,
                          const std::string& public_key, SshSigner& signer) const;

 private:
  ClientResponse Send(const std::string& route, const nlohmann::json& body) const;

  ControllerAddress address_;
  HttpTransport transport_;
};

}  // namespace naim::client
