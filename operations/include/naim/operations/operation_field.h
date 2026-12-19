#pragma once

#include <string>
#include <vector>

namespace naim::operations {

// One field of the request body or of the query of an operation. In a query,
// each value is a text: the type says what the text means.
struct OperationField {
  static OperationField Optional(std::string name, std::string type, std::string help);
  static OperationField Required(std::string name, std::string type, std::string help);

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
