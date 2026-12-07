#pragma once

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::office {

struct OfficeModelReply {
  // The JSON object of the answer, or null when the answer is not JSON.
  nlohmann::json object;
  std::string text;
  std::int64_t tokens = 0;
};

// The plane model for office turns. `request_class` is orchestrator or
// background. `response_format` is the structured output of the turn: a JSON
// object (JsonObject()) or a json_schema format. Errors of the transport throw.
class OfficeModel {
 public:
  virtual ~OfficeModel() = default;
  virtual OfficeModelReply Complete(const nlohmann::json& messages,
                                    const std::string& request_class, int max_tokens,
                                    const nlohmann::json& response_format) = 0;

  // The format of a turn that answers with any JSON object.
  static nlohmann::json JsonObject() { return {{"type", "json_object"}}; }
};

}  // namespace naim::office
