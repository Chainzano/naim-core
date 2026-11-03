#include "naim/runtime/prompt_token_budget.h"
#include "naim/runtime/prompt_token_budget_error.h"

#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <vector>

using nlohmann::json;
namespace {
void Check(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
class Tokenizer final : public naim::runtime::PromptTokenizer {
public:
  mutable std::vector<json> requests;
  json result = {{"count", 100}, {"max_model_len", 4096}};
  json Tokenize(const json &input) const override {
    requests.push_back(input);
    return result;
  }
  json ApplyTemplate(const json &) const override {
    throw std::runtime_error("No template fallback expected");
  }
  json Properties() const override {
    throw std::runtime_error("No property fallback expected");
  }
};
json Payload() {
  return {
      {"model", "pinned-model"},
      {"messages",
       json::array(
           {{{"role", "user"},
             {"content",
              json::array({{{"type", "text"}, {"text", "Точный текст\r\n"}},
                           {{"type", "image_url"},
                            {"image_url",
                             {{"url", "data:image/png;base64,AA=="}}}}})}}})},
      {"tools", json::array({{{"type", "function"},
                              {"function", {{"name", "read_source"}}}}})},
      {"tool_choice", "auto"},
      {"chat_template_kwargs", {{"enable_thinking", true}}},
      {"max_tokens", 512},
      {"__naim_max_prompt_tokens", 3000}};
}
} // namespace
int main() try {
  Tokenizer tokenizer;
  const naim::runtime::PromptTokenBudget budget(tokenizer);
  const auto payload = Payload();
  const auto measurement = budget.Inspect(payload);
  Check(measurement.at("admitted") == true &&
            measurement.at("generation_calls") == 0 &&
            measurement.at("details").at("prompt_tokens") == 100,
        "Inspection did not report exact tokenizer admission");
  Check(tokenizer.requests.size() == 1 &&
            tokenizer.requests[0].at("messages") == payload.at("messages") &&
            tokenizer.requests[0].at("tools") == payload.at("tools") &&
            tokenizer.requests[0].at("chat_template_kwargs") ==
                payload.at("chat_template_kwargs") &&
            tokenizer.requests[0].at("add_generation_prompt") == true &&
            !tokenizer.requests[0].contains("__naim_max_prompt_tokens"),
        "Inspection omitted actual media/tools/template or leaked internal "
        "budget fields");
  Check(payload == Payload(), "Inspection changed its caller payload");
  tokenizer.result["count"] = 3001;
  Check(budget.Inspect(payload).at("admitted") == false,
        "Configured prompt policy was ignored");
  tokenizer.result["count"] = 200;
  tokenizer.result["max_model_len"] = 768;
  Check(budget.Inspect(payload).at("admitted") == false,
        "Output and safety reservation were omitted");
  tokenizer.result["count"] = 3328;
  tokenizer.result["max_model_len"] = 4096;
  auto model_only = payload;
  model_only.erase("__naim_max_prompt_tokens");
  Check(budget.Inspect(model_only).at("admitted") == true,
        "A request without a separate prompt cap lost its model-window check");
  tokenizer.result["count"] = 3329;
  Check(budget.Inspect(model_only).at("admitted") == false,
        "The exact final model-window boundary was not enforced");
  bool unavailable = false;
  tokenizer.result = {{"count", "guessed"}};
  try {
    (void)budget.Inspect(payload);
  } catch (const naim::runtime::PromptTokenBudgetError &error) {
    unavailable =
        error.status_code == 503 &&
        error.payload.at("error").at("code") == "token_count_unavailable";
  }
  Check(unavailable, "A missing tokenizer became an estimated token budget");
  auto disabled = payload;
  disabled["__naim_max_prompt_tokens"] = 0;
  tokenizer.requests.clear();
  const auto prepared = budget.Prepare(disabled);
  Check(!prepared.contains("__naim_max_prompt_tokens") &&
            tokenizer.requests.empty(),
        "Disabled legacy preparation leaked an internal field or called the "
        "tokenizer");
  std::cout << "Prompt budget inspection passed; no model generation\n";
  return 0;
} catch (const std::exception &error) {
  std::cerr << error.what() << '\n';
  return 1;
}
