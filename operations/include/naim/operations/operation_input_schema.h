#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// The JSON Schema of the arguments of an operation: the path arguments, "body"
// and "query". An operation that forwards all methods also has "method".
class OperationInputSchema final {
 public:
  static nlohmann::json Of(const Operation& operation);
  // The schema for an MCP client: without the fields that MCP does not offer,
  // and "body" and "query" permit no other fields.
  static nlohmann::json ForMcp(const Operation& operation);
  // The names of the arguments in a path, in their order. The rest of a path
  // has a "*" at its end.
  static std::vector<std::string> PathArguments(const std::string& path);

 private:
  static nlohmann::json Body(const Operation& operation);
  // The fields only have a description. The handler refuses a wrong query.
  static nlohmann::json Query(const Operation& operation);
  static nlohmann::json Field(const OperationField& field);
};

}  // namespace naim::operations
