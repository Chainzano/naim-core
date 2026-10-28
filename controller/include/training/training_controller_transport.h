#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace naim::controller {
// Shared bounded transport. Payload authentication and encryption belong to
// each protocol; this function never adds a user session or a credential.
nlohmann::json SendControllerPeerMessage(const std::string &endpoint,
                                          const std::string &path,
                                          const nlohmann::json &envelope,
                                          long timeout_ms = 20000);
std::string TrainingControllerEndpoint(const std::string &endpoint);
nlohmann::json
SendTrainingControllerLinkMessage(const std::string &endpoint,
                                  const nlohmann::json &envelope);
} // namespace naim::controller
