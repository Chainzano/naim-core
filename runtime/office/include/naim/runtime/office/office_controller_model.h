#pragma once

#include <string>

#include "naim/runtime/office/office_model.h"

namespace naim::office {

// Calls the plane model through the controller interaction route with
// provided context only. The office authenticates with the plane runtime
// token; the request class header sets the dispatch priority.
class OfficeControllerModel final : public OfficeModel {
 public:
  struct Settings {
    std::string controller_url;
    std::string plane_name;
    std::string instance_name;
    std::string node_name;
    std::string plane_runtime_token;
    int timeout_ms = 300000;
  };

  explicit OfficeControllerModel(Settings settings);

  OfficeModelReply Complete(const nlohmann::json& messages, const std::string& request_class,
                            int max_tokens, const nlohmann::json& response_format) override;

  // The chat request of the office. The office gives all context itself, so
  // the request is provided-only: no stored conversation and no web lookup.
  static nlohmann::json BuildPayload(const nlohmann::json& messages, int max_tokens,
                                     const nlohmann::json& response_format);

  // The JSON object in a model answer: plain JSON, a fenced block, or the
  // first object in the text.
  static nlohmann::json ExtractObject(const std::string& text);

 private:
  Settings settings_;
};

}  // namespace naim::office
