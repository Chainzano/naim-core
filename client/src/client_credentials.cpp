#include "naim/client/client_credentials.h"

#include <algorithm>
#include <cstdlib>

#include "naim/client/client_request_error.h"

namespace naim::client {

ClientCredentials::ClientCredentials(const std::string& name, const std::string& prefix,
                                     const std::string& value) {
  const bool printable = std::ranges::all_of(
      value, [](const char letter) { return letter >= ' ' && letter <= '~'; });
  if (!printable || value.find_first_not_of(' ') == std::string::npos) {
    throw ClientRequestError(
        "The credential is empty or has a character that a header cannot have.");
  }
  header_ = {name, prefix + value};
}

ClientCredentials ClientCredentials::AccessKey(const std::string& key) {
  return {"Authorization", "Bearer ", key};
}

ClientCredentials ClientCredentials::SessionToken(const std::string& token) {
  return {"X-NAIM-Session-Token", "", token};
}

ClientCredentials ClientCredentials::Cookie(const std::string& cookie) {
  return {"Cookie", "", cookie};
}

ClientCredentials ClientCredentials::FromEnvironment() {
  for (const auto& [variable, make] :
       {std::pair{"NAIM_CONTROLLER_SESSION_TOKEN", &SessionToken},
        std::pair{"NAIM_CONTROLLER_TOKEN", &SessionToken},
        std::pair{"NAIM_CONTROLLER_BEARER_TOKEN", &AccessKey},
        std::pair{"NAIM_CONTROLLER_COOKIE", &Cookie}}) {
    if (const char* value = std::getenv(variable); value != nullptr && *value != '\0') {
      // An environment file can leave a line end after the value.
      std::string text = value;
      text.erase(text.find_last_not_of("\r\n") + 1);
      return make(text);
    }
  }
  return {};
}

const std::optional<std::pair<std::string, std::string>>& ClientCredentials::Header() const {
  return header_;
}

}  // namespace naim::client
