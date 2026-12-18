#include "naim/runtime/office/office_result_schema.h"

#include <stdexcept>
#include <utility>

#include <nlohmann/json-schema.hpp>

#include "naim/runtime/office/office_text.h"

namespace naim::office {

OfficeResultSchema::OfficeResultSchema(nlohmann::json schema) : schema_(std::move(schema)) {
  if (!schema_.is_object()) {
    throw std::invalid_argument("result_schema must be a JSON object");
  }
  try {
    nlohmann::json_schema::json_validator validator;
    validator.set_root_schema(schema_);
  } catch (const std::exception& error) {
    throw std::invalid_argument(std::string("result_schema is not valid: ") +
                                Clip(error.what(), 300));
  }
}

bool OfficeResultSchema::Matches(const nlohmann::json& value) const {
  nlohmann::json_schema::json_validator validator;
  validator.set_root_schema(schema_);
  try {
    validator.validate(value);
  } catch (const std::exception&) {
    return false;
  }
  return true;
}

}  // namespace naim::office
