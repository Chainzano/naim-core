#pragma once

#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

namespace naim::runtime {

class PromptTokenBudgetError : public std::runtime_error {
 public:
  PromptTokenBudgetError(int status, nlohmann::json error)
      : std::runtime_error(error.at("code").get<std::string>()),
        status_code(status), payload{{"error", std::move(error)}} {}
  int status_code;
  nlohmann::json payload;
};

using TokenizerRequest = std::function<nlohmann::json(
    const std::string&, const std::string&, const nlohmann::json&)>;

// Return the exact request after checking its rendered prompt. vLLM accepts
// messages at /tokenize. llama.cpp renders them before it tokenizes content.
inline nlohmann::json PreparePromptTokenBudget(
    nlohmann::json payload, const TokenizerRequest& request,
    std::int64_t model_context = 0) {
  using nlohmann::json;
  const auto limit = payload.value("__naim_max_prompt_tokens", std::int64_t{0});
  payload.erase("__naim_max_prompt_tokens");
  if (limit <= 0) return payload;
  std::int64_t count = -1;
  std::int64_t output = -1;
  try {
    json input{{"messages", payload.at("messages")},
               {"add_generation_prompt", true}};
    for (const auto* field : {"model", "tools", "tool_choice", "chat_template_kwargs",
                              "chat_template", "reasoning_effort", "add_generation_prompt",
                              "continue_final_message", "add_special_tokens"})
      if (payload.contains(field)) input[field] = payload.at(field);
    auto result = request("POST", "/tokenize", input);
    if (result.is_object() && result.value("count", json{}).is_number_integer()) {
      count = result.at("count").get<std::int64_t>();
      if (result.value("max_model_len", json{}).is_number_integer())
        model_context = result.at("max_model_len").get<std::int64_t>();
    } else if (result.is_object() && result.value("tokens", json{}).is_array()) {
      const auto rendered = request("POST", "/apply-template", input);
      const auto prompt = rendered.at("prompt").get<std::string>();
      if (prompt.empty()) throw std::runtime_error("empty rendered prompt");
      result = request("POST", "/tokenize",
                       {{"content", prompt}, {"add_special", true}, {"parse_special", true}});
      const auto& tokens = result.at("tokens");
      if (!tokens.is_array() || tokens.empty())
        throw std::runtime_error("rendered prompt has no tokens");
      for (const auto& token : tokens)
        if (!token.is_number_integer()) throw std::runtime_error("invalid token ID");
      count = static_cast<std::int64_t>(tokens.size());
    }
    if (model_context <= 0) {
      const auto props = request("GET", "/props", json::object());
      model_context = props.at("default_generation_settings").at("n_ctx").get<std::int64_t>();
    }
    output = payload.value("max_tokens", std::int64_t{512});
    if (count < 0 || model_context <= 0 || output <= 0)
      throw std::runtime_error("invalid prompt budget measurement");
  } catch (const std::exception&) {
    throw PromptTokenBudgetError(503, {{"code", "token_count_unavailable"}, {"retryable", true}});
  }
  if (count > limit || output >= model_context || model_context - output <= 256 ||
      count > model_context - output - 256)
    throw PromptTokenBudgetError(400,
        {{"code", "context_length_exceeded"}, {"retryable", false},
         {"details", {{"prompt_tokens", count}, {"max_prompt_tokens", limit},
                      {"max_model_len", model_context}, {"max_tokens", output}}}});
  return payload;
}
}  // namespace naim::runtime
