#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "naim/operations/operation.h"

namespace naim::controller {

// The fields that an MCP call can have in "body" and "query".
class McpOperationFields final {
 public:
  // Throws std::invalid_argument with the name of the first field that the
  // operation does not have, or that MCP does not offer.
  static void Check(const operations::Operation& operation, const nlohmann::json& arguments);

 private:
  static void CheckPart(const operations::Operation& operation, const nlohmann::json& arguments,
                        const std::string& part,
                        const std::vector<operations::OperationField>& fields);
};

}  // namespace naim::controller
