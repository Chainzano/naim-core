#include "naim/control/interaction/interaction_public_response.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>
using namespace naim::controller;
namespace {
using Json = nlohmann::json;
void Check(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}
Json Call(const std::string &id, const std::string &name,
          const std::string &arguments) {
  return {{"id", id},
          {"type", "function"},
          {"function", {{"name", name}, {"arguments", arguments}}}};
}
// The tool that a request forces: tool_choice "required" with one tool. The
// retries use only a string tool_choice, which every engine accepts.
std::string ForcedTool(const Json &payload) {
  const auto &tools = payload.at("tools");
  return payload.at("tool_choice") == "required" && tools.size() == 1
             ? tools.at(0).at("function").at("name").get<std::string>()
             : std::string{};
}
} // namespace
int interaction_public_response_tests() {
  PlaneInteractionResolution resolution;
  resolution.desired_state.interaction.emplace();
  resolution.desired_state.interaction->response_protocol = "public-v1";
  resolution.desired_state.interaction->action_explanations_enabled = true;
  InteractionRequestContext context;
  context.request_id = "request-1";
  context.payload = {
      {"messages", Json::array({{{"role", "user"}, {"content", "test"}}})},
      {"tools", Json::array()}};
  ResolvedInteractionPolicy policy;
  auto exercise = [&](std::string raw, std::string finish, bool progress,
                      bool disconnect = false) {
    std::string partial;
    Json events = Json::array();
    bool early = false;
    int rounds = 0;
    auto result = ExecutePublicResponseWithRunner(
        resolution, context, policy,
        [&](const Json &payload, int round, const auto &send) {
          ++rounds;
          Check(payload.at("tools").size() == 2 || !ForcedTool(payload).empty(),
                "plane must own public tools");
          Check(payload.at("tool_choice") == "required",
                "public protocol must require a structured tool response");
          const auto &text_schema = payload.at("tools")
                                        .front()
                                        .at("function")
                                        .at("parameters")
                                        .at("properties")
                                        .at("text");
          Check(!text_schema.contains("maxLength"),
                "model schema must not carry the slow text length constraint");
          const auto name =
              progress && round == 0 ? "report_progress" : "finish_response";
          const auto args =
              progress && round == 0
                  ? std::string(
                        R"({"kind":"action_explanation","summary":"Checking the source."})")
                  : raw;
          send("trace", {{"reasoning", "PRIVATE"}});
          send("delta",
               {{"reasoning_content", "PRIVATE"}, {"delta", "PRIVATE"}});
          send("delta",
               {{"tool_calls",
                 Json::array({{{"index", 0}, {"function", nullptr}}})}});
          send("delta",
               {{"tool_calls",
                 Json::array({{{"index", 0},
                               {"function",
                                {{"name", name}, {"arguments", nullptr}}}}})}});
          for (std::size_t i = 0; i < args.size(); ++i) {
            send("delta",
                 {{"tool_calls",
                   Json::array({{{"index", 0},
                                 {"function",
                                  {{"name", nullptr},
                                   {"arguments", args.substr(i, 1)}}}}})}});
            if (!partial.empty() && i + 1 < args.size())
              early = true;
          }
          StreamedInteractionSegmentResult segment;
          segment.summary.finish_reason = finish;
          segment.assistant_message = {
              {"role", "assistant"},
              {"reasoning_content", "PRIVATE"},
              {"tool_calls",
               Json::array(
                   {{{"id", "tool-1"},
                     {"type", "function"},
                     {"function", {{"name", name}, {"arguments", args}}}}})}};
          return segment;
        },
        [&](const auto &event, const Json &value) {
          Check(value.at("seq") == events.size() + 1, "sequence must increase");
          Check(value.at("request_id") == "request-1",
                "request scope required");
          // Also prove each delta is valid UTF-8 when serialized.
          const auto encoded = value.dump();
          Check(encoded.find("PRIVATE") == std::string::npos,
                "reasoning leaked");
          events.push_back(event);
          if (event == "response.delta")
            partial += value.at("delta").template get<std::string>();
          return !(disconnect && event == "response.delta");
        });
    if (result.completion_status == "completed") {
      Check(early, "text must arrive before final JSON");
      Check(partial == result.content, "stream must equal final text");
      Check(rounds == (progress ? 2 : 1), "progress continuation lost");
    }
    return result;
  };
  context.payload["preferred_language"] = "en";
  Check(exercise(R"({"language":"en","text":"An English answer.","result":{}})",
                 "tool_calls", false)
                .completion_status == "completed",
        "declared output language must match the selected language");
  Check(exercise(R"({"language":"ru","text":"An answer.","result":{}})",
                 "tool_calls", false)
                .completion_status == "failed",
        "a different declared language must fail the contract");
  context.payload.erase("preferred_language");
  const std::string text = "Ответ: **да**.\n\n- café\n- 🌍";
  auto raw =
      Json{{"text", text}, {"result", Json::object()}}.dump(-1, ' ', true);
  Check(exercise(raw, "tool_calls", true).content == text,
        "Unicode/Markdown changed");
  Check(exercise(Json{{"text", text}, {"result", Json::object()}}.dump(),
                 "tool_calls", false)
                .content == text,
        "byte-fragmented UTF-8 failed");
  Check(exercise(raw, "length", false).completion_status == "failed",
        "truncated response accepted");
  Check(exercise(raw.substr(0, raw.size() - 2), "tool_calls", false)
                .completion_status == "failed",
        "invalid JSON accepted");
  Check(exercise(R"({"text":"one","text":"two","result":{}})", "tool_calls",
                 false)
                .completion_status == "failed",
        "duplicate text accepted");
  Check(exercise(R"({"text":"valid","result":{"unexpected":1}})", "tool_calls",
                 false)
                .public_response.at("result") == Json::object(),
        "without an application result schema the model result is ignored");
  context.payload["application_result_schema"] = {{"type", "object"},
                                                  {"maxProperties", 0}};
  Check(exercise(R"({"text":"valid","result":{"unexpected":1}})", "tool_calls",
                 false)
                .stop_reason == "response_schema_invalid",
        "schema violations need a typed failure without private output");
  context.payload.erase("application_result_schema");
  Check(exercise(
            Json{{"text", std::string(30000, 'x')}, {"result", Json::object()}}
                .dump(),
            "tool_calls", false)
                .completion_status == "completed",
        "Controller must accept a long answer within the new limit");
  Check(exercise(
            Json{{"text", std::string(48001, 'x')}, {"result", Json::object()}}
                .dump(),
            "tool_calls", false)
                .stop_reason == "response_schema_invalid",
        "Controller must still reject text above its length limit");
  const auto incomplete = ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [](const Json &, int, const auto &) -> StreamedInteractionSegmentResult {
        throw std::runtime_error(
            "upstream interaction stream ended without completion event");
      },
      [](const auto &, const Json &) { return true; });
  Check(incomplete.stop_reason == "response_upstream_incomplete",
        "an incomplete upstream stream must not look like a schema failure");
  bool disconnected = false;
  try {
    disconnected =
        exercise(raw, "tool_calls", false, true).completion_status == "failed";
  } catch (const std::runtime_error &) {
    disconnected = true;
  }
  Check(disconnected, "delivery failure accepted");
  resolution.desired_state.interaction->action_explanations_enabled = false;
  context.payload["tools"] = Json::array(
      {{{"type", "function"},
        {"function",
         {{"name", "read_company"}, {"parameters", {{"type", "object"}}}}}}});
  int emitted = 0;
  auto tool_result = ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [&](const Json &payload, int, const auto &) {
        Check(payload.at("tools").size() == 3,
              "disabled explanation tool must be absent");
        Check(!payload.contains("application_result_schema"),
              "internal schema leaked to runtime");
        StreamedInteractionSegmentResult segment;
        segment.assistant_message = {
            {"reasoning_content", "PRIVATE"},
            {"content", "PRIVATE"},
            {"tool_calls", Json::array({{{"id", "read-1"},
                                         {"type", "function"},
                                         {"function",
                                          {{"name", "read_company"},
                                           {"arguments", "{}"}}}}})}};
        return segment;
      },
      [&](const std::string &event, const Json &value) {
        Check(event != "response.explanation" &&
                  event != "response.reasoning_summary",
              "disabled model explanations leaked");
        Check(value.dump().find("PRIVATE") == std::string::npos,
              "tool continuation leaked reasoning");
        ++emitted;
        return true;
      });
  Check(tool_result.completion_status == "tool_required" && emitted == 3,
        "domain tool must be delegated, not executed by NAIM");
  Check(tool_result.public_response.at("continuation_messages").back() ==
            tool_result.assistant_message,
        "tool continuation lost");
  resolution.desired_state.interaction->action_explanations_enabled = true;
  resolution.desired_state.interaction->thinking_enabled = true;
  resolution.desired_state.interaction->reasoning_summaries_enabled = true;
  resolution.desired_state.inference.reasoning_parser = "configured-parser";
  const std::string action =
      R"({"kind":"action_explanation","summary":"Check company records."})";
  const std::string summary =
      R"({"kind":"reasoning_summary","summary":"The records agree."})";
  const std::string final = R"({"text":"Answer: **yes**.","result":{}})";
  auto respond = [&](const Json &calls, const auto &send,
                     bool fragment_arguments = false) {
    for (std::size_t index = 0; index < calls.size(); ++index) {
      const auto &function = calls.at(index).at("function");
      if (!fragment_arguments) {
        send("delta",
             {{"tool_calls",
               Json::array({{{"index", index}, {"function", function}}})}});
        continue;
      }
      send("delta",
           {{"tool_calls", Json::array({{{"index", index},
                                         {"function",
                                          {{"name", function.at("name")},
                                           {"arguments", nullptr}}}}})}});
      const auto arguments = function.at("arguments").get<std::string>();
      for (const char byte : arguments)
        send("delta",
             {{"tool_calls",
               Json::array({{{"index", index},
                             {"function",
                              {{"name", nullptr},
                               {"arguments", std::string(1, byte)}}}}})}});
    }
    StreamedInteractionSegmentResult segment;
    segment.assistant_message = {{"tool_calls", calls},
                                 {"reasoning_content", "PRIVATE"}};
    return segment;
  };
  auto long_context = context;
  long_context.payload["tools"] = Json::array();
  auto long_with_tools = context;
  auto long_policy = policy;
  long_policy.policy.max_tokens = 100;
  long_policy.policy.max_total_completion_tokens = 400;
  long_policy.policy.max_continuations = 3;
  long_policy.policy.max_elapsed_time_ms = 300000;
  long_policy.policy.thinking_enabled = true;
  auto recovery_resolution = resolution;
  recovery_resolution.desired_state.inference.runtime_engine = "vllm";
  recovery_resolution.desired_state.inference.reasoning_parser = "qwen3";
  std::string draft;
  int resets = 0;
  auto chunked = ExecutePublicResponseWithRunner(
      recovery_resolution, long_with_tools, long_policy,
      [&](const Json &payload, int turn, const auto &send) {
        StreamedInteractionSegmentResult segment;
        if (turn == 0) {
          Check(!payload.contains("thinking_token_budget"),
                "first answer must keep the plane reasoning budget");
          segment = respond(
              Json::array({Call("old", "finish_response",
                                R"({"text":"Old draft","result":{}})")}),
              send);
          segment.summary.finish_reason = "length";
        } else if (turn == 1) {
          Check(payload.at("thinking_token_budget") == 50,
                "truncated answer must reserve tokens for the answer");
          Check(ForcedTool(payload) == "append_response",
                "truncated answer must request a bounded part");
          segment = respond(Json::array({Call("part", "append_response",
                                              R"({"text":"Part one. "})")}),
                            send);
        } else {
          Check(payload.at("thinking_token_budget") == 50,
                "later answer parts must keep a bounded reasoning budget");
          segment = respond(
              Json::array({Call("final", "finish_response",
                                R"({"text":"Part two.","result":{}})")}),
              send);
        }
        segment.summary.completion_tokens = 100;
        return segment;
      },
      [&](const std::string &event, const Json &value) {
        if (event == "response.delta")
          draft += value.at("delta").get<std::string>();
        if (event == "response.reset") {
          draft = value.at("text").get<std::string>();
          ++resets;
        }
        return true;
      });
  Check(chunked.completion_status == "completed" &&
            chunked.content == "Part one. Part two." &&
            draft == chunked.content && resets == 1 &&
            chunked.total_completion_tokens == 300,
        "truncated output must reset its draft and complete in bounded parts");
  auto repeated_truncation = ExecutePublicResponseWithRunner(
      recovery_resolution, long_context, long_policy,
      [&](const Json &payload, int turn, const auto &send) {
        if (turn == 0)
          Check(!payload.contains("thinking_token_budget"),
                "first reasoning attempt must use the plane budget");
        else
          Check(payload.at("thinking_token_budget") == (turn == 1 ? 50 : 25),
                "repeated truncation must reduce the reasoning budget");
        if (turn == 2) {
          auto segment = respond(
              Json::array({Call("last", "finish_response",
                                R"({"text":"Recovered.","result":{}})")}),
              send);
          segment.summary.completion_tokens = 100;
          return segment;
        }
        StreamedInteractionSegmentResult segment;
        segment.summary.finish_reason = "length";
        segment.summary.completion_tokens = 100;
        return segment;
      },
      {});
  Check(repeated_truncation.completion_status == "completed" &&
            repeated_truncation.content == "Recovered.",
        "a second truncated turn must recover with a smaller thinking budget");
  auto paired_chunk = ExecutePublicResponseWithRunner(
      resolution, long_context, long_policy,
      [&](const Json &payload, int turn, const auto &send) {
        if (turn == 0)
          return respond(Json::array({Call("summary-part", "report_progress", summary),
                                      Call("answer-part", "append_response",
                                           R"({"text":"First part. "})")}),
                         send);
        const auto &messages = payload.at("messages");
        Check(messages.size() >= 4 &&
                  messages.at(messages.size() - 2).at("tool_call_id") ==
                      "summary-part" &&
                  messages.back().at("tool_call_id") == "answer-part",
              "paired append must acknowledge both tool calls");
        return respond(Json::array({Call("answer-end", "finish_response",
                                         R"({"text":"Last part.","result":{}})")}),
                       send);
      },
      {});
  Check(paired_chunk.completion_status == "completed" &&
            paired_chunk.content == "First part. Last part.",
        "paired summary and append must keep a valid continuation");
  int malformed_turns = 0;
  auto malformed = ExecutePublicResponseWithRunner(
      resolution, long_context, long_policy,
      [&](const Json &payload, int, const auto &send) {
        ++malformed_turns;
        if (malformed_turns == 1)
          return respond(Json::array(), send);
        Check(ForcedTool(payload) == "finish_response",
              "malformed direct answer must retry with a required final tool");
        return respond(
            Json::array({Call("fixed", "finish_response",
                              R"({"text":"Recovered.","result":{}})")}),
            send);
      },
      {});
  Check(malformed_turns == 2 && malformed.completion_status == "completed" &&
            malformed.content == "Recovered.",
        "malformed tool output must get one bounded repair attempt");
  int model_calls = 0;
  Json paired_events = Json::array();
  auto paired_tool = ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [&](const Json &payload, int, const auto &send) {
        ++model_calls;
        Check(payload.at("tool_choice") == "required" &&
                  payload.at("parallel_tool_calls") == false,
              "paired app call must use one model turn");
        return respond(
            Json::array({Call("progress-1", "report_progress", action),
                         Call("read-2", "read_company", "{}")}),
            send);
      },
      [&](const std::string &event, const Json &value) {
        Check(value.dump().find("PRIVATE") == std::string::npos,
              "paired call leaked private reasoning");
        paired_events.push_back(event);
        return true;
      });
  Check(model_calls == 1 && paired_tool.completion_status == "tool_required" &&
            paired_tool.assistant_message.at("tool_calls").size() == 2,
        "paired app call did not return after one model turn");
  Check(paired_tool.public_response.at("continuation_messages").size() == 2 &&
            paired_tool.public_response.at("continuation_messages")
                    .back()
                    .at("tool_call_id") == "progress-1" &&
            paired_tool.public_response.at("public_updates").size() == 1 &&
            std::count(paired_events.begin(), paired_events.end(),
                       Json("response.explanation")) == 1,
        "paired progress acknowledgement or event missing");
  const auto inline_action =
      Json{{"_naim_public_update", Json::parse(action)}, {"limit", 1}}.dump();
  model_calls = 0;
  Json inline_events = Json::array();
  auto inline_tool = ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [&](const Json &payload, int, const auto &send) {
        ++model_calls;
        Check(payload.at("tools").size() == 3 &&
                  payload.at("tools")
                          .at(0)
                          .at("function")
                          .at("parameters")
                          .at("required") ==
                      Json::array({"_naim_public_update"}),
              "application update must be required in the first turn");
        return respond(
            Json::array({Call("read-inline", "read_company", inline_action)}),
            send, true);
      },
      [&](const std::string &event, const Json &value) {
        Check(value.dump().find("PRIVATE") == std::string::npos,
              "inline update leaked private reasoning");
        inline_events.push_back(event);
        return true;
      });
  Check(model_calls == 1 && inline_tool.completion_status == "tool_required" &&
            inline_tool.assistant_message.at("tool_calls")
                    .at(0)
                    .at("function")
                    .at("arguments") == R"({"limit":1})" &&
            inline_tool.public_response.at("public_updates").size() == 1 &&
            std::count(inline_events.begin(), inline_events.end(),
                       Json("response.explanation")) == 1,
        "inline action must use one model call and hide the internal field");
  resolution.desired_state.interaction->action_explanations_enabled = false;
  Json disabled_events = Json::array();
  auto disabled_action = ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [&](const Json &, int, const auto &send) {
        return respond(
            Json::array({Call("read-disabled", "read_company", inline_action)}),
            send, true);
      },
      [&](const std::string &event, const Json &) {
        disabled_events.push_back(event);
        return true;
      });
  Check(disabled_action.completion_status == "failed" &&
            std::find(disabled_events.begin(), disabled_events.end(),
                      Json("response.explanation")) == disabled_events.end(),
        "disabled explanations must not publish an embedded update");
  resolution.desired_state.interaction->action_explanations_enabled = true;
  model_calls = 0;
  auto direct = ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [&](const Json &payload, int, const auto &send) {
        ++model_calls;
        Check(payload.at("tool_choice") == "required",
              "direct answer must not force progress");
        return respond(
            Json::array({Call("finish-1", "finish_response", final)}), send);
      },
      {});
  Check(model_calls == 1 && direct.completion_status == "completed" &&
            direct.public_response.at("public_updates").empty(),
        "direct answer with unused tools took an extra model turn");
  Json final_events = Json::array();
  model_calls = 0;
  auto paired_final = ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [&](const Json &, int, const auto &send) {
        ++model_calls;
        return respond(
            Json::array({Call("summary-1", "report_progress", summary),
                         Call("finish-2", "finish_response", final)}),
            send);
      },
      [&](const std::string &event, const Json &) {
        final_events.push_back(event);
        return true;
      });
  auto summary_event = std::find(final_events.begin(), final_events.end(),
                                 Json("response.reasoning_summary"));
  auto text_event = std::find(final_events.begin(), final_events.end(),
                              Json("response.delta"));
  Check(model_calls == 1 && paired_final.completion_status == "completed" &&
            summary_event != final_events.end() &&
            text_event != final_events.end() && text_event < summary_event &&
            paired_final.content == "Answer: **yes**.",
        "paired summary must follow verified streamed final text");
  const auto inline_final = Json{
      {"_naim_public_update", Json::parse(summary)},
      {"text", "Answer: **yes**."},
      {"result",
       Json::object()}}.dump();
  model_calls = 0;
  final_events.clear();
  auto summary_final = ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [&](const Json &payload, int, const auto &send) {
        ++model_calls;
        Check(payload.at("tools").size() == 3 &&
                  payload.at("tools")
                      .at(1)
                      .at("function")
                      .at("parameters")
                      .at("properties")
                      .contains("_naim_public_update"),
              "finish schema must offer the public summary field");
        return respond(Json::array({Call("finish-inline", "finish_response",
                                         inline_final)}),
                       send, true);
      },
      [&](const std::string &event, const Json &) {
        final_events.push_back(event);
        return true;
      });
  summary_event = std::find(final_events.begin(), final_events.end(),
                            Json("response.reasoning_summary"));
  text_event = std::find(final_events.begin(), final_events.end(),
                         Json("response.delta"));
  Check(model_calls == 1 && summary_final.completion_status == "completed" &&
            summary_event != final_events.end() &&
            text_event != final_events.end() && text_event < summary_event,
        "inline summary must follow verified final text in one model call");
  resolution.desired_state.interaction->reasoning_summaries_enabled = false;
  disabled_events.clear();
  auto disabled_summary = ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [&](const Json &, int, const auto &send) {
        return respond(Json::array({Call("finish-disabled", "finish_response",
                                         inline_final)}),
                       send, true);
      },
      [&](const std::string &event, const Json &) {
        disabled_events.push_back(event);
        return true;
      });
  Check(disabled_summary.completion_status == "failed" &&
            std::find(disabled_events.begin(), disabled_events.end(),
                      Json("response.reasoning_summary")) ==
                disabled_events.end(),
        "disabled summaries must not publish an embedded update");
  resolution.desired_state.interaction->reasoning_summaries_enabled = true;
  for (bool wrong_summary : {false, true}) {
    model_calls = 0;
    auto fallback = ExecutePublicResponseWithRunner(
        resolution, context, policy,
        [&](const Json &payload, int round, const auto &send) {
          ++model_calls;
          if (round == 1)
            Check(ForcedTool(payload) == "report_progress" &&
                      payload.at("parallel_tool_calls") == false,
                  "fallback must force one action explanation");
          if (round == 0 && wrong_summary)
            return respond(
                Json::array({Call("wrong-1", "report_progress", summary),
                             Call("read-1", "read_company", "{}")}),
                send);
          if (round == 1)
            return respond(
                Json::array({Call("progress-2", "report_progress", action)}),
                send);
          return respond(Json::array({Call("read-3", "read_company", "{}")}),
                         send);
        },
        {});
    Check(model_calls == 3 && fallback.completion_status == "tool_required" &&
              fallback.public_response.at("public_updates").size() == 1 &&
              fallback.public_response.at("continuation_messages").size() == 3,
          "missing action explanation must retry before app execution");
  }
  auto continued = context;
  continued.payload["messages"].push_back(
      {{"role", "assistant"},
       {"tool_calls",
        Json::array({Call("prior", "report_progress", action)})}});
  model_calls = 0;
  auto after_progress = ExecutePublicResponseWithRunner(
      resolution, continued, policy,
      [&](const Json &, int, const auto &send) {
        ++model_calls;
        return respond(Json::array({Call("read-1", "read_company", "{}")}),
                       send);
      },
      {});
  Check(model_calls == 1 && after_progress.completion_status == "tool_required",
        "prior action explanation must not repeat");
  auto invalid_pair = ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [&](const Json &, int, const auto &send) {
        return respond(Json::array({Call("read-1", "read_company", "{}"),
                                    Call("read-2", "read_company", "{}")}),
                       send);
      },
      {});
  Check(invalid_pair.completion_status == "failed" &&
            invalid_pair.stop_reason == "parallel_response_tools",
        "two application calls must be rejected");
  auto reversed_pair = ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [&](const Json &, int, const auto &send) {
        return respond(
            Json::array({Call("read-1", "read_company", "{}"),
                         Call("progress-2", "report_progress", action)}),
            send);
      },
      {});
  Check(reversed_pair.completion_status == "failed" &&
            reversed_pair.stop_reason == "parallel_response_tools",
        "progress after an application call must be rejected");
  auto no_retry_budget = policy;
  no_retry_budget.policy.max_continuations = 0;
  auto bounded_retry = ExecutePublicResponseWithRunner(
      resolution, context, no_retry_budget,
      [&](const Json &, int, const auto &send) {
        return respond(Json::array({Call("read-1", "read_company", "{}")}),
                       send);
      },
      {});
  Check(bounded_retry.completion_status == "failed" &&
            bounded_retry.stop_reason == "response_budget",
        "fallback must respect the continuation limit");
  auto deadline = policy;
  deadline.policy.max_elapsed_time_ms = 0;
  auto timed_out = ExecutePublicResponseWithRunner(
      resolution, context, deadline,
      [](const Json &, int, const auto &) -> StreamedInteractionSegmentResult {
        throw std::runtime_error("expired request reached the model");
      },
      {});
  Check(timed_out.stop_reason == "response_deadline", "deadline not enforced");

  // Exhaust all valid public feature combinations, including JSON-only
  // delivery.
  context.payload["tools"] = Json::array();
  for (bool streaming : {false, true})
    for (bool actions : {false, true})
      for (bool thinking : {false, true})
        for (bool summaries : {false, true}) {
          if (summaries && !thinking)
            continue;
          auto &settings = *resolution.desired_state.interaction;
          settings.response_streaming_enabled = streaming;
          settings.action_explanations_enabled = actions;
          settings.thinking_enabled = thinking;
          settings.reasoning_summaries_enabled = summaries;
          // The old diagnostic switch must not enable any public feature.
          settings.intermediate_output_enabled = !actions;
          resolution.desired_state.inference.reasoning_parser =
              thinking ? "configured-parser" : "";
          Json updates = Json::array();
          if (actions)
            updates.push_back({{"kind", "action_explanation"},
                               {"summary", "Check the records."}});
          if (summaries)
            updates.push_back({{"kind", "reasoning_summary"},
                               {"summary", "The records support this result; "
                                           "missing dates limit certainty."}});
          auto runner = [&](const Json &payload, int round, const auto &send) {
            Check(payload.at("tools").size() == 2,
                  "public tool availability must match plane functions");
            const bool update = round < static_cast<int>(updates.size());
            const auto name = update ? "report_progress" : "finish_response";
            const auto args =
                update ? updates.at(round)
                       : Json{{"text", text}, {"result", Json::object()}};
            send("progress", {{"phase", "model"}});
            send("delta", {{"reasoning_content", "PRIVATE"}});
            send("delta",
                 {{"tool_calls",
                   Json::array(
                       {{{"index", 0},
                         {"function",
                          {{"name", name}, {"arguments", args.dump()}}}}})}});
            StreamedInteractionSegmentResult segment;
            segment.assistant_message = {
                {"tool_calls",
                 Json::array(
                     {{{"id", "typed-progress"},
                       {"type", "function"},
                       {"function",
                        {{"name", name}, {"arguments", args.dump()}}}}})}};
            return segment;
          };
          std::string delivered;
          int context_stages = 0;
          int model_stages = 0;
          auto response = ExecutePublicResponseWithRunner(
              resolution, context, policy, runner,
              [&](const std::string &event, const Json &value) {
                Check(value.dump().find("PRIVATE") == std::string::npos,
                      "raw reasoning must remain private");
                if (event == "response.progress") {
                  Check(value.at("source") == "runtime",
                        "stages must have a runtime source");
                  if (value.at("phase") == "context_ready")
                    ++context_stages;
                  if (value.at("phase") == "model")
                    ++model_stages;
                }
                if (event == "response.delta")
                  delivered += value.at("delta").get<std::string>();
                if (event == "response.started")
                  Check(value.at("response_features")
                                .at("response_streaming")
                                .at("effective") == streaming,
                        "request must expose effective snapshot");
                Check(event != "response.explanation" || actions,
                      "disabled actions leaked");
                Check(event != "response.reasoning_summary" || summaries,
                      "disabled reasoning summary leaked");
                return true;
              });
          Check(response.completion_status == "completed",
                "feature matrix did not complete");
          Check(context_stages == 1 &&
                    model_stages == static_cast<int>(updates.size()) + 1,
                "runtime stages must not depend on text streaming or model "
                "explanation settings");
          Check(delivered == (streaming ? text : ""),
                "streaming switch did not govern text delivery");
          Check(response.public_response.at("public_updates").size() ==
                    updates.size(),
                "JSON lost typed public updates");
          auto json_response = ExecutePublicResponseWithRunner(
              resolution, context, policy, runner, {});
          Check(json_response.public_response == response.public_response,
                "JSON and SSE final results differ");
        }

  {
    // A schema fault of an application tool update is not a final answer:
    // no forced finish retry, the response fails at once as before.
    auto app_context = context;
    app_context.payload["tools"] = Json::array(
        {{{"type", "function"},
          {"function",
           {{"name", "read_company"}, {"parameters", {{"type", "object"}}}}}}});
    int calls = 0;
    const auto failed = ExecutePublicResponseWithRunner(
        resolution, app_context, policy,
        [&](const Json &payload, int, const auto &send) {
          ++calls;
          Check(ForcedTool(payload).empty(), "no forced tool for an update fault");
          return respond(
              Json::array({Call("read-1", "read_company",
                                R"({"_naim_public_update":{"kind":"bad","summary":""}})")}),
              send);
        },
        [](const std::string &, const Json &) { return true; });
    Check(failed.completion_status == "failed" && calls == 1 &&
              (failed.stop_reason == "response_schema_invalid" ||
               failed.stop_reason == "response_progress_invalid"),
          "an application tool update fault fails without a finish retry");
  }

  std::cout << "ok: public response streaming, Unicode, isolation, truncation, "
               "schema and disconnect\n";
  return 0;
}
