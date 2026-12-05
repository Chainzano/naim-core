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
// background. Errors of the transport throw.
class OfficeModel {
 public:
  virtual ~OfficeModel() = default;
  virtual OfficeModelReply Complete(const nlohmann::json& messages,
                                    const std::string& request_class, int max_tokens) = 0;
};

}  // namespace naim::office
