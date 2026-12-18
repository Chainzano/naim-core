#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/control/interaction/interaction_upstream_event_parser.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void TestDecodesChunkedBody() {
  const naim::controller::InteractionUpstreamEventParser parser;
  std::string encoded = "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
  std::string decoded;
  bool stream_finished = false;
  const bool progressed =
      parser.DecodeAvailableChunkedHttpBody(encoded, &decoded, &stream_finished);
  Expect(progressed, "parser should decode available chunked body");
  Expect(decoded == "hello world", "parser should concatenate decoded chunks");
  Expect(stream_finished, "parser should mark stream_finished on zero chunk");
  std::cout << "ok: interaction-upstream-decodes-chunked-body" << '\n';
}

void TestExtractsUsageAndFinishReasonDefaults() {
  const naim::controller::InteractionUpstreamEventParser parser;
  const nlohmann::json payload = {
      {"choices", nlohmann::json::array({nlohmann::json{{"finish_reason", "length"}}})},
  };
  const auto usage = parser.ExtractInteractionUsage(payload);
  Expect(
      parser.ExtractInteractionFinishReason(payload) == "length",
      "parser should extract finish_reason");
  Expect(usage.at("prompt_tokens").get<int>() == 0,
         "parser should default prompt_tokens when usage is missing");
  std::cout << "ok: interaction-upstream-extracts-usage-and-finish-reason" << '\n';
}

void TestConsumesSseFrame() {
  const naim::controller::InteractionUpstreamEventParser parser;
  std::string buffer =
      "event: delta\n"
      "data: {\"delta\":\"a\"}\n"
      "\n";
  naim::controller::InteractionSseFrame frame;
  Expect(parser.TryConsumeSseFrame(buffer, &frame), "parser should consume SSE frame");
  Expect(frame.event_name == "delta", "parser should parse event name");
  Expect(frame.data == "{\"delta\":\"a\"}", "parser should parse data payload");
  Expect(buffer.empty(), "parser should remove consumed frame from buffer");
  std::cout << "ok: interaction-upstream-consumes-sse-frame" << '\n';
}

void TestExtractsAndMergesToolCalls() {
  const naim::controller::InteractionUpstreamEventParser parser;
  const nlohmann::json tool_call = {
      {"id", "call-1"},
      {"type", "function"},
      {"function", {{"name", "weather"}, {"arguments", "{}"}}},
  };
  const nlohmann::json message = {
      {"role", "assistant"},
      {"content", nullptr},
      {"tool_calls", nlohmann::json::array({tool_call})},
  };
  const nlohmann::json payload = {
      {"choices",
       nlohmann::json::array({nlohmann::json{
           {"message", message},
           {"finish_reason", "tool_calls"},
       }})},
  };
  const auto extracted_message = parser.ExtractAssistantMessage(payload);
  Expect(
      parser.HasToolCalls(extracted_message),
      "parser should detect assistant tool calls");

  nlohmann::json accumulated = nlohmann::json::array();
  parser.MergeToolCallDeltas(
      &accumulated,
      nlohmann::json::array({nlohmann::json{
          {"index", 0},
          {"id", "call-1"},
          {"type", "function"},
          {"function", {{"name", "weather"}, {"arguments", "{\"city\":"}}},
      }}));
  parser.MergeToolCallDeltas(
      &accumulated,
      nlohmann::json::array({nlohmann::json{
          {"index", 0},
          {"function", {{"arguments", "\"Kyiv\"}"}}},
      }}));
  Expect(
      accumulated.at(0).at("function").at("arguments").get<std::string>() ==
          "{\"city\":\"Kyiv\"}",
      "parser should concatenate tool-call argument fragments");
  std::cout << "ok: interaction-upstream-merges-tool-calls" << '\n';
}

}  // namespace

int interaction_upstream_event_parser_tests() {
  TestDecodesChunkedBody();
  TestExtractsUsageAndFinishReasonDefaults();
  TestConsumesSseFrame();
  TestExtractsAndMergesToolCalls();
  return 0;
}
