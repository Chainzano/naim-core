#include <iostream>
#include <stdexcept>
#include <string>

#include "interaction/interaction_continuation_payload_builder.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void TestBuildAddsAssistantContextAndContinuationPrompt() {
  const naim::controller::InteractionContinuationPayloadBuilder builder;
  naim::controller::InteractionCompletionPolicy policy;
  policy.max_total_completion_tokens = 800;
  policy.thinking_enabled = false;

  const nlohmann::json payload = {
      {"messages", nlohmann::json::array({nlohmann::json{
          {"role", "user"},
          {"content", "Original question"},
      }})},
  };

  const auto result = builder.Build(payload, "Partial answer", policy, false, 120);
  Expect(result.at("messages").is_array(), "continuation payload should keep messages array");
  Expect(result.at("messages").size() == 3, "continuation payload should append assistant and user messages");
  Expect(result.at("messages").at(1).at("role").get<std::string>() == "assistant",
         "continuation payload should append assistant context");
  Expect(result.at("messages").at(1).at("content").get<std::string>() == "Partial answer",
         "continuation payload should include accumulated assistant text");
  Expect(result.at("messages").at(2).at("role").get<std::string>() == "user",
         "continuation payload should append continuation prompt");
  std::cout << "ok: interaction-continuation-payload-appends-context" << '\n';
}

void TestBuildPreservesPlaneThinkingForContinuationTurn() {
  const naim::controller::InteractionContinuationPayloadBuilder builder;
  for (const bool thinking_enabled : {false, true}) {
    naim::controller::InteractionCompletionPolicy policy;
    policy.max_total_completion_tokens = 1000;
    policy.thinking_enabled = thinking_enabled;
    for (const auto& kwargs : {nlohmann::json{{"enable_thinking", !thinking_enabled}},
                               nlohmann::json("invalid"), nlohmann::json(nullptr)}) {
      const nlohmann::json payload = {
          {"chat_template_kwargs", kwargs},
          {"reasoning_effort", "none"},
      };
      for (const auto* text : {"", "Partial answer"}) {
        const auto result = builder.Build(payload, text, policy, true, 200);
        Expect(result.at("chat_template_kwargs") ==
                   nlohmann::json{{"enable_thinking", thinking_enabled},
                                  {"reasoning_effort", thinking_enabled ? "high" : "none"}},
               "continuation must preserve the plane thinking setting");
        Expect(!result.contains("reasoning_effort"),
               "continuation must remove alternate thinking controls");
        Expect(result.at("messages").size() == (std::string(text).empty() ? 1 : 2),
               "continuation must retain the assistant context when present");
        Expect(result.at("messages").dump().find("hidden reasoning") == std::string::npos,
               "continuation must not add hidden-thinking prose");
      }
    }
  }
  std::cout << "ok: interaction-continuation-payload-preserves-plane-thinking" << '\n';
}

}  // namespace

int interaction_continuation_payload_builder_tests() {
  TestBuildAddsAssistantContextAndContinuationPrompt();
  TestBuildPreservesPlaneThinkingForContinuationTurn();
  return 0;
}
