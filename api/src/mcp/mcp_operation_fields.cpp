#include "naim/api/mcp/mcp_operation_fields.h"

#include <algorithm>
#include <stdexcept>

namespace naim::controller {

void McpOperationFields::Check(const operations::Operation& operation,
                               const nlohmann::json& arguments) {
  CheckPart(operation, arguments, "body", operation.fields);
  CheckPart(operation, arguments, "query", operation.query);
}

void McpOperationFields::CheckPart(const operations::Operation& operation,
                                   const nlohmann::json& arguments, const std::string& part,
                                   const std::vector<operations::OperationField>& fields) {
  // The schema refuses a part with another type.
  if (!arguments.is_object() || !arguments.contains(part) || !arguments.at(part).is_object()) {
    return;
  }
  for (const auto& [name, value] : arguments.at(part).items()) {
    if (part == "body" && name == "revision" && operation.revision) {
      continue;
    }
    const auto field = std::ranges::find(fields, name, &operations::OperationField::name);
    if (field == fields.end()) {
      throw std::invalid_argument(operation.name + " has no " + part + " field '" + name +
                                  "'. Read the fields with naim_describe.");
    }
    if (!field->mcp) {
      throw std::invalid_argument("MCP does not offer the " + part + " field '" + name + "' of " +
                                  operation.name + ".");
    }
  }
}

}  // namespace naim::controller
