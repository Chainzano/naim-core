#include "naim/operations/operation_field.h"

#include <utility>

namespace naim::operations {

OperationField OperationField::Optional(std::string name, std::string type, std::string help) {
  return {.name = std::move(name),
          .type = std::move(type),
          .help = std::move(help),
          .required = false};
}

OperationField OperationField::Required(std::string name, std::string type, std::string help) {
  return {.name = std::move(name), .type = std::move(type), .help = std::move(help)};
}

}  // namespace naim::operations
