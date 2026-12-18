#pragma once
#include "naim/http/controller_http_types.h"
#include <nlohmann/json.hpp>
#include <string>
namespace naim::controller {
nlohmann::json McpOperationCatalog();
HttpRequest McpOperationRequest(const nlohmann::json &operation,
                                const nlohmann::json &arguments);
bool McpOperationAllowed(const nlohmann::json &key,
                         const nlohmann::json &operation);
nlohmann::json McpCompactResult(const nlohmann::json &value,
                                const nlohmann::json &options);
} // namespace naim::controller
