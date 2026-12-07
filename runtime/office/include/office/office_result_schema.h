#pragma once

#include <cstddef>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::office {

// The JSON schema of a goal result. When a goal has a result schema, the
// orchestrator gives the result as one JSON object that matches it.
class OfficeResultSchema final {
 public:
  static constexpr std::size_t kMaxSchemaChars = 16000;

  // Throws std::invalid_argument when the schema is not a valid JSON schema
  // object.
  explicit OfficeResultSchema(nlohmann::json schema);

  // The validator message can contain the value, so the result has no reason.
  bool Matches(const nlohmann::json& value) const;

 private:
  nlohmann::json schema_;
};

}  // namespace naim::office
