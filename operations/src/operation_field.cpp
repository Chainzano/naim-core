#include "naim/operations/operation_field.h"

#include <utility>

namespace naim::operations {

OperationField OperationField::Optional(std::string name, std::string type, std::string help) {
  return {.name = std::move(name),
          .type = std::move(type),
          .help = std::move(help),
          .required = false};
}

OperationField OperationField::NotForMcp(std::string name, std::string type, std::string help) {
  auto field = Optional(std::move(name), std::move(type), std::move(help));
  field.mcp = false;
  return field;
}

OperationField OperationField::Required(std::string name, std::string type, std::string help) {
  return {.name = std::move(name), .type = std::move(type), .help = std::move(help)};
}

}  // namespace naim::operations
