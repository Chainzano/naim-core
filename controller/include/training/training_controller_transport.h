#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace naim::controller {
std::string TrainingControllerEndpoint(const std::string &endpoint);
nlohmann::json
SendTrainingControllerLinkMessage(const std::string &endpoint,
                                  const nlohmann::json &envelope);
} // namespace naim::controller
