#include "naim/runtime/interaction/interaction_prompt_budget.h"

#include <stdexcept>
#include <utility>
#include <nlohmann/json.hpp>

#include "naim/http/controller_http_transport.h"
#include "naim/runtime/prompt_token_budget.h"
#include "naim/runtime/prompt_token_budget_error.h"

namespace naim::interaction_runtime {

InteractionPromptBudget::InteractionPromptBudget(naim::controller::ControllerEndpointTarget target)
    : target_(std::move(target)) {
  target_.base_path.clear();
}

nlohmann::json InteractionPromptBudget::Send(
    const std::string& method, const std::string& path, const std::string& body) const {
  const auto response = SendControllerHttpRequest(target_, method, path, body, {}, 10000);
  if (response.status_code != 200) throw std::runtime_error("tokenizer endpoint unavailable");
  return nlohmann::json::parse(response.body);
}

nlohmann::json InteractionPromptBudget::Tokenize(const nlohmann::json& input) const {
  return Send("POST", "/tokenize", input.dump());
}

nlohmann::json InteractionPromptBudget::ApplyTemplate(const nlohmann::json& input) const {
  return Send("POST", "/apply-template", input.dump());
}

nlohmann::json InteractionPromptBudget::Properties() const {
  return Send("GET", "/props", "");
}

std::optional<HttpResponse> InteractionPromptBudget::Prepare(std::string* body) const {
  auto payload = nlohmann::json::parse(*body);
  if (!payload.contains("__naim_max_prompt_tokens")) return std::nullopt;
  try {
    *body = naim::runtime::PromptTokenBudget{*this}.Prepare(std::move(payload)).dump();
  } catch (const naim::runtime::PromptTokenBudgetError& error) {
    HttpResponse response;
    response.status_code = error.status_code;
    response.content_type = "application/json";
    response.body = error.payload.dump();
    return response;
  }
  return std::nullopt;
}

HttpResponse InteractionPromptBudget::Inspect(const std::string &body) const {
  HttpResponse response;
  response.content_type = "application/json";
  try {
    response.body = naim::runtime::PromptTokenBudget{*this}
                        .Inspect(nlohmann::json::parse(body))
                        .dump();
    response.status_code = 200;
    response.headers["x-naim-context-mode"] = "provided_only";
  } catch (const naim::runtime::PromptTokenBudgetError &error) {
    response.status_code = error.status_code;
    response.body = error.payload.dump();
  }
  return response;
}

}  // namespace naim::interaction_runtime
