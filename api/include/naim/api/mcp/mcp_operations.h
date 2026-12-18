#pragma once
#include "naim/http/controller_http_types.h"
#include "naim/operations/operation.h"
#include <nlohmann/json.hpp>
namespace naim::controller {
// What an MCP client sees of an operation. It has no HTTP route.
nlohmann::json McpOperationDescription(const operations::Operation &operation);
HttpRequest McpOperationRequest(const operations::Operation &operation,
                                const nlohmann::json &arguments);
bool McpOperationAllowed(const nlohmann::json &key,
                         const operations::Operation &operation);
nlohmann::json McpCompactResult(const nlohmann::json &value,
                                const nlohmann::json &options);
} // namespace naim::controller
