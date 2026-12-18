#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/control/interaction/interaction_text_post_processor.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void TestPreservesVisibleContent() {
  const naim::controller::InteractionTextPostProcessor processor;
  const std::vector<std::string> cases = {
      "| Item | EUR |\n| --- | ---: |\n| First | 125.50 |\n| Second | 125.50 |\n",
      "1. First\n2. Second\n   - Nested\n",
      "    first();\n    first();\n    second();\n",
      "```cpp\nfor (;;) {\n  tick();\n  tick();\n}\n```\n",
      "Analysis:\n\n1. This is the requested heading.\n2. Keep both points.\n",
      "The user's prompt explicitly states: keep this quotation.\n\nKeep the next paragraph.\n",
      "A repeated row. A repeated row.",
      "Price: 125.50 EUR. Version 1.2.3. Dr. Silva.",
      "The HTML example is <think>literal markup</think>."};
  for (const auto& text : cases) {
    Expect(processor.SanitizeInteractionText(text) == text,
           "visible content must retain exact bytes, layout and repetitions");
    const nlohmann::json payload = {{"choices", {{{"message", {{"content", text},
        {"reasoning", "separate channel"}}}}}}};
    Expect(processor.ExtractInteractionText(payload) == text,
           "reasoning metadata must not alter visible content");
  }
  std::cout << "ok: interaction-text-preserves-visible-content" << '\n';
}

void TestRemovesCompletionMarkers() {
  const naim::controller::InteractionTextPostProcessor processor;
  bool marker_seen = false;
  const std::string cleaned = processor.RemoveCompletionMarkers(
      "part [[TASK_COMPLETE]] end [[TASK_COMPLETE]]",
      "[[TASK_COMPLETE]]",
      &marker_seen);
  Expect(marker_seen, "processor should detect completion markers");
  Expect(cleaned == "part  end ", "processor should remove all completion markers");
  std::cout << "ok: interaction-text-removes-markers" << '\n';
}

void TestSanitizesBareCompletionMarker() {
  const naim::controller::InteractionTextPostProcessor processor;
  Expect(
      processor.SanitizeInteractionText("[[TASK_COMPLETE]]").empty(),
      "processor should strip a bare completion marker from visible text");
  std::cout << "ok: interaction-text-sanitizes-bare-marker" << '\n';
}

void TestConsumesSplitCompletionMarker() {
  const naim::controller::InteractionTextPostProcessor processor;
  naim::controller::CompletionMarkerFilterState state;
  const std::string first = processor.ConsumeCompletionMarkerFilteredChunk(
      state,
      "hello [[TASK_",
      "[[TASK_COMPLETE]]",
      false);
  const std::string second = processor.ConsumeCompletionMarkerFilteredChunk(
      state,
      "COMPLETE]] world",
      "[[TASK_COMPLETE]]",
      true);
  Expect(first.empty(), "processor should retain prefix while marker may still be incomplete");
  Expect(second == "hello  world", "processor should suppress split completion marker");
  Expect(state.marker_seen, "processor should record marker_seen across chunks");
  std::cout << "ok: interaction-text-consumes-split-marker" << '\n';
}

void TestUtf8SafeSuffixAvoidsBrokenPrefix() {
  const naim::controller::InteractionTextPostProcessor processor;
  const std::string value = std::string("ab") + "\xD0\x96" + "cd";
  const std::string suffix = processor.Utf8SafeSuffix(value, 3);
  Expect(suffix == "cd", "processor should avoid starting inside utf8 continuation bytes");
  std::cout << "ok: interaction-text-utf8-safe-suffix" << '\n';
}

void TestMachineContractPreservesJsonBytes() {
  const naim::controller::InteractionTextPostProcessor processor;
  const std::string json_text = R"({"confidence":0.95,"title":"test"})";
  const nlohmann::json payload =
      {{"choices", {{{"message", {{"content", json_text}}}}}}};
  Expect(processor.ExtractMachineContractText(payload) == json_text,
         "machine contract extraction must preserve JSON bytes");
  std::cout << "ok: interaction-text-preserves-machine-contract" << '\n';
}

void TestToolCallWithNullContentHasNoVisibleText() {
  const naim::controller::InteractionTextPostProcessor processor;
  const nlohmann::json message = {
      {"role", "assistant"},
      {"content", nullptr},
      {"tool_calls", nlohmann::json::array({nlohmann::json{{"id", "call-1"}}})},
  };
  const nlohmann::json payload = {
      {"choices", nlohmann::json::array({nlohmann::json{{"message", message}}})},
  };
  Expect(
      processor.ExtractInteractionText(payload).empty(),
      "tool-call response with null content should have no visible text");
  std::cout << "ok: interaction-text-allows-null-tool-call-content" << '\n';
}

}  // namespace

int interaction_text_post_processor_tests() {
  TestPreservesVisibleContent();
  TestRemovesCompletionMarkers();
  TestSanitizesBareCompletionMarker();
  TestConsumesSplitCompletionMarker();
  TestUtf8SafeSuffixAvoidsBrokenPrefix();
  TestMachineContractPreservesJsonBytes();
  TestToolCallWithNullContentHasNoVisibleText();
  return 0;
}
