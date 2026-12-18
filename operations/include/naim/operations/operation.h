#pragma once

#include <optional>
#include <string>
#include <vector>

#include "naim/operations/operation_field.h"

namespace naim::operations {

// One capability of the platform and its HTTP route.
struct Operation {
  // For example "planes.start".
  std::string name;
  // An MCP key has permissions for each module. The name can start with
  // another word: storage.policy.read is in the module "training".
  std::string module;
  std::string method;
  // A part in braces is an argument, for example "/api/v1/planes/{id}".
  std::string path;
  std::string description;
  // false: the operation only reads.
  bool apply = false;
  bool body = false;
  // The smallest revision that the body can name. Empty: the body has no
  // revision.
  std::optional<int> revision = std::nullopt;
  std::vector<OperationField> fields = {};
  // Text for the argument {id}.
  std::string id_help = {};
};

}  // namespace naim::operations
