#include "interaction/interaction_public_response.h"
#include <iostream>
#include <stdexcept>
using namespace naim::controller;
namespace {
using Json = nlohmann::json;
void Check(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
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
          Check(payload.at("tools").size() == 2, "plane must own public tools");
          Check(payload.at("tool_choice") == "required",
                "public protocol must require a structured tool response");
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
          send("delta", {{"tool_calls",
                          Json::array({{{"index", 0},
                                        {"function", {{"name", name}}}}})}});
          for (std::size_t i = 0; i < args.size(); ++i) {
            send("delta",
                 {{"tool_calls",
                   Json::array(
                       {{{"index", 0},
                         {"function", {{"arguments", args.substr(i, 1)}}}}})}});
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
                .completion_status == "failed",
        "invalid result accepted");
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
        Check(payload.at("tools").size() == 2,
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
        Check(event != "response.explanation" && event != "response.progress",
              "disabled progress leaked");
        Check(value.dump().find("PRIVATE") == std::string::npos,
              "tool continuation leaked reasoning");
        ++emitted;
        return true;
      });
  Check(tool_result.completion_status == "tool_required" && emitted == 2,
        "domain tool must be delegated, not executed by NAIM");
  Check(tool_result.public_response.at("continuation_messages").back() ==
            tool_result.assistant_message,
        "tool continuation lost");
  resolution.desired_state.interaction->action_explanations_enabled = true;
  auto check_progress_phase = [&](bool continued) {
    auto input = context;
    if (continued)
      input.payload["messages"].push_back(
          {{"role", "assistant"},
           {"tool_calls", Json::array({{{"function",
                                         {{"name", "report_progress"},
                                          {"arguments", "{}"}}}}})}});
    auto result = ExecutePublicResponseWithRunner(
        resolution, input, policy,
        [&](const Json &payload, int round, const auto &) {
          const bool first = !continued && round == 0;
          Check(
              first ? payload.at("tool_choice").is_object()
                    : payload.at("tool_choice") == "required",
              "progress phase must run once across application continuations");
          if (first)
            Check(payload.at("tool_choice").at("function").at("name") ==
                      "report_progress",
                  "first tool-capable turn must explain its purpose");
          StreamedInteractionSegmentResult segment;
          segment.assistant_message = {
              {"tool_calls",
               Json::array(
                   {{{"id", "step"},
                     {"type", "function"},
                     {"function",
                      {{"name", first ? "report_progress" : "read_company"},
                       {"arguments",
                        first
                            ? R"({"kind":"action_explanation","summary":"Check company records."})"
                            : "{}"}}}}})}};
          return segment;
        },
        {});
    Check(result.completion_status == "tool_required",
          "progress must continue to the application");
  };
  check_progress_phase(false);
  check_progress_phase(true);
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
            Check(payload.at("tools").size() == (actions || summaries ? 2 : 1),
                  "public tool availability must match plane functions");
            const bool update = round < static_cast<int>(updates.size());
            const auto name = update ? "report_progress" : "finish_response";
            const auto args =
                update ? updates.at(round)
                       : Json{{"text", text}, {"result", Json::object()}};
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
          auto response = ExecutePublicResponseWithRunner(
              resolution, context, policy, runner,
              [&](const std::string &event, const Json &value) {
                Check(value.dump().find("PRIVATE") == std::string::npos,
                      "raw reasoning must remain private");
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

  std::cout << "ok: public response streaming, Unicode, isolation, truncation, "
               "schema and disconnect\n";
  return 0;
}
