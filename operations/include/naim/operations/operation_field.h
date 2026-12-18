#pragma once

#include <string>
#include <vector>

namespace naim::operations {

// One field of the request body of an operation.
struct OperationField {
  std::string name;
  std::string type;
  std::string help = {};
  bool required = true;
  // The element type of an array.
  std::string items = {};
  // The permitted values. Empty: all values.
  std::vector<std::string> values = {};
  // The only fields of an object. Empty: the object can have all fields.
  std::vector<OperationField> properties = {};
};

}  // namespace naim::operations
