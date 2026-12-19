#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

// Sends a message to another controller or to the connector. The size and the
// time of an exchange have a limit. Each protocol signs or encrypts its own
// messages: this class never adds a user session or a credential.
class PeerControllerClient final {
 public:
  static constexpr const char* kTrainingPath = "/api/v1/training/controller-links/exchange";
  static constexpr const char* kDelegationPath = "/api/v1/delegation/exchange";

  PeerControllerClient() = delete;

  // Checks an HTTP or HTTPS address and gives its normal form. Throws
  // std::invalid_argument for any other address.
  static std::string Endpoint(const std::string& endpoint);

  // `path` is one of the two paths above.
  static nlohmann::json Send(const std::string& endpoint, const std::string& path,
                             const nlohmann::json& envelope, long timeout_ms = 20000);
};

}  // namespace naim::controller
