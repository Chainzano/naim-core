#pragma once

#include <optional>
#include <string>

#include "naim/control/interaction/interaction_types.h"
#include "naim/http/controller_http_transport.h"
#include "naim/runtime/prompt_tokenizer.h"

namespace naim::interaction_runtime {

class InteractionPromptBudget final : private naim::runtime::PromptTokenizer {
 public:
  explicit InteractionPromptBudget(naim::controller::ControllerEndpointTarget target);
  std::optional<HttpResponse> Prepare(std::string* body) const;
  HttpResponse Inspect(const std::string &body) const;

private:
  nlohmann::json Tokenize(const nlohmann::json& input) const override;
  nlohmann::json ApplyTemplate(const nlohmann::json& input) const override;
  nlohmann::json Properties() const override;
  nlohmann::json Send(const std::string& method, const std::string& path,
                      const std::string& body) const;
  naim::controller::ControllerEndpointTarget target_;
};

}  // namespace naim::interaction_runtime
