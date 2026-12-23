#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/control/interaction/interaction_request_contract_support.h"
#include "naim/control/interaction/interaction_service.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void TestParsesTrimmedPublicSessionId() {
  const naim::controller::InteractionRequestContractSupport support;
  const nlohmann::json payload{{"session_id", "  sess-123  "}};
  const auto session_id = support.ParsePublicSessionId(payload);
  Expect(session_id.has_value(), "support should parse session_id");
  Expect(*session_id == "sess-123", "support should trim session_id");
  std::cout << "ok: interaction-request-contract-parses-session-id" << '\n';
}

void TestAllowsOpenAiToolFields() {
  const naim::controller::InteractionRequestContractSupport support;
  const nlohmann::json payload{
      {"messages", nlohmann::json::array()},
      {"tools", nlohmann::json::array()},
      {"tool_choice", "auto"}};
  std::string field_name;
  Expect(
      !support.PayloadContainsUnsupportedInteractionField(payload, &field_name),
      "support should allow OpenAI-compatible tool fields");
  std::cout << "ok: interaction-request-contract-allows-openai-tools" << '\n';
}

void TestDetectsUnsupportedLegacyFunctionField() {
  const naim::controller::InteractionRequestContractSupport support;
  const nlohmann::json payload{{"messages", nlohmann::json::array()}, {"functions", nlohmann::json::array()}};
  std::string field_name;
  Expect(
      support.PayloadContainsUnsupportedInteractionField(payload, &field_name),
      "support should detect unsupported legacy function fields");
  Expect(field_name == "functions", "support should report offending field name");
  std::cout << "ok: interaction-request-contract-detects-unsupported-legacy-function-field" << '\n';
}

naim::controller::PlaneInteractionResolution BuildReadyResolution() {
  naim::controller::PlaneInteractionResolution resolution;
  resolution.status_payload = {
      {"served_model_name", "qwen"},
      {"active_model_id", "qwen"},
  };
  return resolution;
}

void TestValidatesOpenAiToolFields() {
  const naim::controller::InteractionRequestValidator validator;
  naim::controller::InteractionRequestContext context;
  const nlohmann::json payload = {
      {"messages", nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", "weather"}}})},
      {"tools",
       nlohmann::json::array({nlohmann::json{
           {"type", "function"},
           {"function",
            {{"name", "weather"},
             {"description", "Get weather"},
             {"parameters", {{"type", "object"}}}}},
       }})},
      {"tool_choice", "auto"},
  };
  Expect(
      !validator.ValidateAndNormalizeRequest(
          BuildReadyResolution(), payload, &context).has_value(),
      "validator should accept OpenAI-compatible tool fields");

  naim::controller::InteractionRequestContext invalid_context;
  const auto error = validator.ValidateAndNormalizeRequest(
      BuildReadyResolution(),
      nlohmann::json{
          {"messages", payload.at("messages")},
          {"tools", nlohmann::json::array({nlohmann::json{
                        {"type", "function"},
                        {"function", {{"name", ""}}},
                    }})},
      },
      &invalid_context);
  Expect(error.has_value(), "validator should reject a tool without a name");
  Expect(
      error->details.at("field").get<std::string>() ==
          "tools[0].function.name",
      "validator should identify the malformed tool field");

  naim::controller::InteractionRequestContext unknown_choice_context;
  nlohmann::json unknown_choice_payload = payload;
  unknown_choice_payload["tool_choice"] = {
      {"type", "function"},
      {"function", {{"name", "unknown"}}},
  };
  const auto unknown_choice_error = validator.ValidateAndNormalizeRequest(
      BuildReadyResolution(), unknown_choice_payload, &unknown_choice_context);
  Expect(
      unknown_choice_error.has_value(),
      "validator should reject a named choice that is absent from tools");
  std::cout << "ok: interaction-request-contract-validates-openai-tools" << '\n';
}

void TestValidatesToolResultMessages() {
  const naim::controller::InteractionRequestValidator validator;
  naim::controller::InteractionRequestContext context;
  const nlohmann::json payload = {
      {"messages",
       nlohmann::json::array({
           nlohmann::json{
               {"role", "assistant"},
               {"content", nullptr},
               {"tool_calls",
                nlohmann::json::array({nlohmann::json{
                    {"id", "call-1"},
                    {"type", "function"},
                    {"function",
                     {{"name", "weather"}, {"arguments", "{}"}}},
                }})},
           },
           nlohmann::json{
               {"role", "tool"},
               {"tool_call_id", "call-1"},
               {"content", "sunny"},
           },
       })},
  };
  Expect(
      !validator.ValidateAndNormalizeRequest(
          BuildReadyResolution(), payload, &context).has_value(),
      "validator should accept assistant tool calls and tool results");

  naim::controller::InteractionRequestContext invalid_context;
  const auto invalid_error = validator.ValidateAndNormalizeRequest(
      BuildReadyResolution(),
      nlohmann::json{
          {"messages",
           nlohmann::json::array({nlohmann::json{
               {"role", "assistant"},
               {"content", nullptr},
               {"tool_calls",
                nlohmann::json::array({nlohmann::json{
                    {"id", "call-1"},
                    {"type", "function"},
                    {"function", {{"name", "weather"}}},
                }})},
           }})},
      },
      &invalid_context);
  Expect(
      invalid_error.has_value(),
      "validator should reject a tool call without an arguments string");
  std::cout << "ok: interaction-request-contract-validates-tool-results" << '\n';
}

void TestBuildsDefaultBrowsingSummary() {
  const naim::controller::InteractionRequestContractSupport support;
  naim::controller::InteractionRequestContext context;
  const auto browsing = support.RequestBrowsingSummary(context);
  Expect(browsing.value("mode", std::string{}) == "disabled",
         "default browsing summary should disable browsing");
  Expect(
      browsing.at("indicator").value("compact", std::string{}) == "web:off",
      "default browsing summary should expose compact disabled indicator");
  std::cout << "ok: interaction-request-contract-default-browsing-summary" << '\n';
}

void TestBuildsResponseHeaders() {
  const naim::controller::InteractionRequestContractSupport support;
  const auto headers = support.BuildInteractionResponseHeaders("req-1");
  Expect(headers.at("X-Naim-Request-Id") == "req-1",
         "support should build request id response header");
  std::cout << "ok: interaction-request-contract-response-headers" << '\n';
}

void TestBuildsContractMetadataPreferringRuntimeIdentity() {
  const naim::controller::InteractionRequestContractSupport support;
  naim::controller::PlaneInteractionResolution resolution;
  resolution.status_payload = {
      {"plane_name", "demo-plane"},
      {"reason", "ready"},
      {"served_model_name", "status-served"},
      {"active_model_id", "status-active"},
  };
  naim::RuntimeStatus runtime_status;
  runtime_status.active_served_model_name = "runtime-served";
  runtime_status.active_model_id = "runtime-active";
  resolution.runtime_status = runtime_status;
  resolution.desired_state.interaction = naim::InteractionSettings{};
  naim::InteractionSettings::CompletionPolicy completion_policy;
  completion_policy.response_mode = "normal";
  completion_policy.max_tokens = 512;
  resolution.desired_state.interaction->completion_policy = completion_policy;
  resolution.desired_state.interaction->thinking_enabled = true;
  resolution.desired_state.interaction->intermediate_output_enabled = true;

  const auto metadata = support.BuildInteractionContractMetadata(
      resolution,
      "req-1",
      std::string("sess-1"),
      3,
      2);
  Expect(metadata.at("served_model_name").get<std::string>() == "runtime-served",
         "metadata should prefer runtime served model");
  Expect(metadata.at("active_model_id").get<std::string>() == "runtime-active",
         "metadata should prefer runtime active model");
  Expect(metadata.at("segment_count").get<int>() == 3,
         "metadata should include segment count");
  Expect(metadata.at("completion_policy").at("thinking_enabled").get<bool>(),
         "metadata should include thinking flag");
  Expect(metadata.at("intermediate_output_enabled").get<bool>(),
         "metadata should include intermediate output flag");
  const auto &features = metadata.at("response_features");
  Expect(features.at("thinking").at("enabled") == true &&
             features.at("thinking").at("supported") == true &&
             features.at("thinking").at("effective") == true &&
             features.at("thinking").at("reason") == "" &&
             features.at("response_streaming").at("supported") == true,
         "default protocol status must include template thinking and streaming support");
  resolution.desired_state.interaction->response_protocol = "public-v1";
  const auto unsupported = support.BuildInteractionContractMetadata(resolution, "req-parser");
  Expect(unsupported.at("response_features").at("thinking").at("effective") == false &&
             unsupported.at("response_features").at("thinking").at("reason") == "reasoning_parser_required",
         "public-v1 thinking must require a structured private channel parser");
  resolution.desired_state.inference.reasoning_parser = "configured-parser";
  resolution.desired_state.interaction->reasoning_summaries_enabled = true;
  resolution.desired_state.interaction->response_streaming_enabled = false;
  const auto enabled = support.BuildInteractionContractMetadata(resolution, "req-2");
  Expect(enabled.at("response_features").at("reasoning_summaries").at("effective") == true &&
             enabled.at("response_features").at("response_streaming").at("effective") == false,
         "status must expose independent effective functions");
  std::cout << "ok: interaction-request-contract-builds-metadata" << '\n';
}

void TestBuildsHostdProxyTransportMetadata() {
  const naim::controller::InteractionRequestContractSupport support;
  naim::controller::PlaneInteractionResolution resolution;
  resolution.status_payload = {
      {"plane_name", "demo-plane"},
      {"reason", "ready"},
  };
  resolution.target = naim::controller::ControllerEndpointTarget{
      "http://127.0.0.1:53156",
      "127.0.0.1",
      53156,
      "",
      "buildhost",
      true,
      "hostd-runtime-proxy",
  };

  const auto metadata = support.BuildInteractionContractMetadata(resolution, "req-2");
  const auto transport = metadata.at("transport");
  Expect(
      transport.value("mode", std::string{}) == "hostd-runtime-proxy",
      "metadata should expose hostd runtime proxy mode");
  Expect(
      transport.value("supports_hostd_proxy", false),
      "metadata should expose hostd proxy support");
  Expect(
      !transport.value("supports_direct_routing", true),
      "metadata should not claim direct routing for remote loopback proxy");
  Expect(transport.value("supports_sse", false),
         "metadata should expose bounded upstream SSE support for assignment "
         "proxy");
  Expect(
      transport.value("node_name", std::string{}) == "buildhost",
      "metadata should expose proxy node");
  std::cout << "ok: interaction-request-contract-hostd-proxy-transport" << '\n';
}

void TestModelMemberKeyMatchesServedName() {
  using namespace naim::controller;
  using nlohmann::json;

  auto member = BuildReadyResolution();
  member.desired_state.parent_plane = "demo-plane";
  member.desired_state.plane_name = "demo-plane--fast";
  member.status_payload = {{"interaction_enabled", true},
                           {"ready", true},
                           {"served_model_name", "qwen"},
                           {"active_model_id", "qwen-upstream"}};
  member.target = ControllerEndpointTarget{};

  PlaneInteractionResolution parent;
  parent.desired_state.plane_name = "demo-plane";
  parent.desired_state.model_members_json = R"([{"name":"fast","model":{"served_model_name":"qwen"}}])";
  const auto resolve_skills = [](const auto&, auto*) {
    return std::optional<InteractionValidationError>{};
  };
  const InteractionStreamRequestResolver stream(
      [&](const auto&, const std::string& plane) {
        if (plane == parent.desired_state.plane_name)
          return parent;
        Expect(plane == member.desired_state.plane_name, "expected the named model member");
        return member;
      },
      resolve_skills);
  std::string upstream_model;
  const InteractionProxyExecutor nonstream(
      [](const auto&, json payload, bool, const auto&, bool) { return payload.dump(); },
      [&](const auto&, const auto&, const auto&, const auto&, const std::string& body,
          const auto&) {
        upstream_model = json::parse(body).at("model");
        return InteractionUpstreamResponse{200, "{}", {}};
      },
      resolve_skills);

  for (const std::string name : {"fast", "qwen"}) {
    const json payload{{"messages", json::array()}, {"model", name}};
    auto stream_payload = payload;
    stream_payload["stream"] = true;
    const auto streamed = stream.Resolve("db", "demo-plane", stream_payload.dump(), "request");
    Expect(streamed.setup.has_value() &&
               streamed.setup->resolution.desired_state.plane_name == "demo-plane--fast" &&
               streamed.setup->request_context.normalized_model == "qwen",
           "stream routing should select the member and send its served model name");
    upstream_model.clear();
    const auto response =
        nonstream.Execute(member, "request", "POST", "/v1/chat/completions", payload.dump());
    Expect(response.passthrough_upstream && upstream_model == "qwen",
           "nonstream routing should send the same served name for either selector");
  }
  const json other{{"messages", json::array()}, {"model", "different-member"}};
  const auto rejected =
      nonstream.Execute(member, "request", "POST", "/v1/chat/completions", other.dump());
  Expect(rejected.json_response.has_value() && rejected.json_response->status_code == 409,
         "a member key must match the selected member plane");
}

void TestStreamStopsOnlyAtParsedDone() {
  using namespace naim::controller;
  using nlohmann::json;

  const std::vector<std::string> chunks{
      "event: delta\r\ndata: {\"delta\":\"literal [DONE]",
      "\"}\r\n\r\ndata: [DO",
      "NE]\r\n\r\n",
  };
  std::size_t next = 0;
  bool closed = false;
  std::string text;
  const InteractionStreamSegmentExecutor executor(
      [](const auto&, json, bool, const auto&, bool) { return std::string("{}"); },
      [&](const auto&, const auto&, const auto&, const auto&) {
        return InteractionStreamingUpstreamConnection{
            false, {}, "event: complete\ndata: {\"finish_reason\":\"length\"}\n\n",
            [&] {
              Expect(next < chunks.size(), "a parsed [DONE] must close before HTTP EOF");
              return chunks.at(next++);
            },
            [&] { closed = true; }};
      },
      [](const auto&, const auto&, const auto&, const auto&) -> InteractionUpstreamResponse {
        throw std::runtime_error("the stream must not fall back");
      },
      [](std::string value) { return value; }, [](const json&) { return json::object(); },
      [](const json&) { return std::string{}; }, [](const json&) { return std::string("stop"); });
  PlaneInteractionResolution resolution;
  resolution.target = ControllerEndpointTarget{};
  InteractionRequestContext request;
  ResolvedInteractionPolicy policy;
  policy.policy.require_completion_marker = false;
  request.payload = json::object();
  const auto result = executor.Execute(
      resolution, request, policy, "session", "request", request.payload, 0,
      [&](const auto&, const std::string& delta) {
        text += delta;
        return true;
      },
      [](const auto&, const auto&) { return true; });
  Expect(closed && next == chunks.size(), "the stream must consume the split terminal event");
  Expect(text == "literal [DONE]", "literal [DONE] inside a delta must remain text");
  Expect(result.summary.finish_reason == "length",
         "the terminal marker must preserve the model stop reason");
}

void TestProvidedStreamRequiresRuntimeAcknowledgement() {
  using namespace naim::controller;
  using nlohmann::json;
  for (const std::string ack : {"", "unsupported", "provided_only"}) {
    int opened = 0, fallback = 0, acknowledged = 0;
    bool closed = false, failed = false;
    const std::string arguments = "{ \"value\": 1.00 }";
    const json call{
        {"index", 0},
        {"id", "provider-call"},
        {"type", "function"},
        {"function", {{"name", "observe"}, {"arguments", arguments}}}};
    const auto wire =
        "data: " +
        json{{"model", "fixture"},
             {"choices",
              json::array({{{"delta", {{"tool_calls", json::array({call})}}},
                            {"finish_reason", "tool_calls"}}})}}
            .dump() +
        "\n\ndata: [DONE]\n\n";
    InteractionStreamSegmentExecutor executor(
        [](const auto &, json, bool, const auto &, bool) {
          return std::string("{}");
        },
        [&](const auto &, const auto &, const auto &, const auto &) {
          ++opened;
          return InteractionStreamingUpstreamConnection{
              false,
              ack.empty()
                  ? std::map<std::string, std::string>{}
                  : std::map<std::string, std::string>{{"x-naim-context-mode",
                                                        ack}},
              wire, [] { return std::string{}; }, [&] { closed = true; }};
        },
        [&](const auto &, const auto &, const auto &, const auto &) {
          ++fallback;
          return InteractionUpstreamResponse{};
        },
        [](std::string text) { return text; },
        [](const json &) { return json::object(); },
        [](const json &) { return std::string{}; },
        [](const json &) { return std::string("stop"); });
    PlaneInteractionResolution resolution;
    resolution.target = ControllerEndpointTarget{};
    InteractionRequestContext request;
    request.payload = {{"context_mode", "provided_only"}};
    ResolvedInteractionPolicy policy;
    policy.policy.require_completion_marker = false;
    StreamedInteractionSegmentResult result;
    try {
      result = executor.Execute(
          resolution, request, policy, "session", "request", request.payload, 0,
          [](const auto &, const auto &) { return true; },
          [&](const auto &event, const auto &) {
            if (event != "progress" && event != "trace_step")
              Expect(acknowledged == 1,
                     "tool output must not precede context acknowledgement");
            return true;
          },
          [&] {
            ++acknowledged;
            return true;
          });
    } catch (const std::runtime_error &) {
      failed = true;
    }
    Expect(opened == 1 && fallback == 0 && closed,
           "provided inference must close its single stream without a hidden "
           "fallback");
    if (ack != "provided_only") {
      Expect(
          failed && acknowledged == 0,
          "missing or wrong runtime context acknowledgement must fail closed");
    } else {
      Expect(!failed && acknowledged == 1 &&
                 result.summary.finish_reason == "tool_calls" &&
                 result.assistant_message.at("tool_calls").at(0).at("id") ==
                     "provider-call" &&
                 result.assistant_message.at("tool_calls")
                         .at(0)
                         .at("function")
                         .at("arguments") == arguments,
             "acknowledged stream must preserve tool identity, literal "
             "arguments and tool stop reason");
    }
  }
  std::cout << "ok: provided-stream-acknowledgement-and-native-tool-stop"
            << '\n';
}

}  // namespace

int interaction_request_contract_support_tests() {
  TestProvidedStreamRequiresRuntimeAcknowledgement();
  TestModelMemberKeyMatchesServedName();
  TestStreamStopsOnlyAtParsedDone();
  TestParsesTrimmedPublicSessionId();
  TestAllowsOpenAiToolFields();
  TestDetectsUnsupportedLegacyFunctionField();
  TestValidatesOpenAiToolFields();
  TestValidatesToolResultMessages();
  TestBuildsDefaultBrowsingSummary();
  TestBuildsResponseHeaders();
  TestBuildsContractMetadataPreferringRuntimeIdentity();
  TestBuildsHostdProxyTransportMetadata();
  return 0;
}
