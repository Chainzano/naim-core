#include "naim/control/interaction/interaction_public_response.h"
#include "naim/control/infra/controller_language_support.h"
#include "naim/control/interaction/interaction_response_features.h"
#include "naim/control/skills/plane_tools_service.h"
#include "naim/state/sqlite_store.h"
#include <algorithm>
#include <array>
#include <boost/json/basic_parser_impl.hpp>
#include <chrono>
#include <limits>
#include <memory>
#include <optional>
#include <nlohmann/json-schema.hpp>
#include <set>
#include <string_view>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
struct ResponseError : std::runtime_error {
  using std::runtime_error::runtime_error;
};
constexpr std::size_t kArgumentLimit = 256 * 1024;
constexpr std::size_t kTextLimit = 192000;
constexpr std::size_t kPublicTextMaxLength = 48000;
constexpr std::size_t kPublicChunkMaxLength = 6000;
constexpr int kMaxModelRetries = 2;
constexpr const char *kPublicUpdateKey = "_naim_public_update";
Json ProgressSchema(bool explanations, bool summaries);
Json Function(const std::string &name, const Json &schema) {
  return {{"type", "function"},
          {"function", {{"name", name}, {"parameters", schema}}}};
}
Json FinishSchema(const Json &result_schema, bool summaries = false) {
  Json schema = {{"type", "object"},
                 {"additionalProperties", false},
                 {"required", {"text", "result"}},
                 {"properties",
                  {{"text",
                    {{"type", "string"},
                     {"minLength", 1},
                     {"maxLength", kPublicTextMaxLength}}},
                   {"result", result_schema}}}};
  if (summaries)
    schema["properties"][kPublicUpdateKey] = ProgressSchema(false, true);
  return schema;
}
Json AppendSchema(bool summaries = false) {
  Json schema = {{"type", "object"},
                 {"additionalProperties", false},
                 {"required", {"text"}},
                 {"properties",
                  {{"text",
                    {{"type", "string"},
                     {"minLength", 1},
                     {"maxLength", kPublicChunkMaxLength}}}}}};
  if (summaries)
    schema["properties"][kPublicUpdateKey] = ProgressSchema(false, true);
  return schema;
}
std::size_t Utf8Codepoints(const std::string &text) {
  return std::count_if(text.begin(), text.end(), [](unsigned char byte) {
    return (byte & 0xc0) != 0x80;
  });
}
Json ProgressSchema(bool explanations, bool summaries) {
  Json kinds = Json::array();
  if (explanations)
    kinds.push_back("action_explanation");
  if (summaries)
    kinds.push_back("reasoning_summary");
  return {{"type", "object"},
          {"additionalProperties", false},
          {"required", {"kind", "summary"}},
          {"properties",
           {{"kind", {{"type", "string"}, {"enum", kinds}}},
            {"summary",
             {{"type", "string"}, {"minLength", 1}, {"maxLength", 240}}}}}};
}
Json ApplicationToolWithUpdate(Json tool, bool require_action) {
  auto &parameters = tool["function"]["parameters"];
  if (!parameters.is_object() || parameters.value("type", "") != "object" ||
      parameters.value("properties", Json::object()).contains(kPublicUpdateKey))
    throw ResponseError("response_tool_contract");
  parameters["properties"][kPublicUpdateKey] = ProgressSchema(true, false);
  if (require_action)
    parameters["required"].push_back(kPublicUpdateKey);
  return tool;
}
void Validate(const Json &schema, const Json &value) {
  nlohmann::json_schema::json_validator validator;
  validator.set_root_schema(schema);
  try {
    validator.validate(value);
  } catch (const std::exception &) {
    // Validator messages can contain model output. Keep failures typed without
    // copying private content into diagnostics.
    throw ResponseError("response_schema_invalid");
  }
}
// Boost.JSON decodes fragments and escape sequences. Only the typed top-level
// text field of finish_response is public. Other strings and tools cannot enter
// this channel.
struct TextHandler {
  static constexpr std::size_t max_array_size = 1024, max_object_size = 1024;
  static constexpr std::size_t max_string_size = kArgumentLimit,
                               max_key_size = 256;
  int depth = 0;
  std::size_t text_codepoints = 0;
  std::string key, nested_key, pending_key, text, update_kind, update_summary;
  std::set<std::string> root_keys, update_keys;
  std::function<void(const std::string &)> emit;
  std::function<void(const Json &)> emit_update;
  bool on_document_begin(boost::system::error_code &) { return true; }
  bool on_document_end(boost::system::error_code &) { return true; }
  bool on_object_begin(boost::system::error_code &) {
    ++depth;
    if (depth == 2 && key == kPublicUpdateKey) {
      update_kind.clear();
      update_summary.clear();
      update_keys.clear();
    }
    return depth <= 32;
  }
  bool on_object_end(std::size_t, boost::system::error_code &) {
    if (depth == 2 && key == kPublicUpdateKey && emit_update)
      emit_update({{"kind", update_kind}, {"summary", update_summary}});
    --depth;
    return true;
  }
  bool on_array_begin(boost::system::error_code &) {
    ++depth;
    return depth <= 32;
  }
  bool on_array_end(std::size_t, boost::system::error_code &) {
    --depth;
    return true;
  }
  bool on_key_part(boost::json::string_view part, std::size_t,
                   boost::system::error_code &) {
    pending_key.append(part.data(), part.size());
    return true;
  }
  bool on_key(boost::json::string_view part, std::size_t,
              boost::system::error_code &ec) {
    on_key_part(part, 0, ec);
    if (depth == 1) {
      key = pending_key;
      if (!root_keys.insert(key).second)
        return false;
    } else if (depth == 2 && key == kPublicUpdateKey) {
      nested_key = pending_key;
      if (!update_keys.insert(nested_key).second)
        return false;
    }
    pending_key.clear();
    return true;
  }
  bool on_string_part(boost::json::string_view part, std::size_t,
                      boost::system::error_code &) {
    if (depth == 1 && key == "text") {
      if (text.size() + part.size() > kTextLimit)
        return false;
      for (const unsigned char byte : part)
        if ((byte & 0xc0) != 0x80)
          ++text_codepoints;
      if (text_codepoints > kPublicTextMaxLength)
        throw ResponseError("response_schema_invalid");
      text.append(part.data(), part.size());
      if (!part.empty())
        emit(std::string(part.data(), part.size()));
    } else if (depth == 2 && key == kPublicUpdateKey) {
      if (nested_key == "kind")
        update_kind.append(part.data(), part.size());
      else if (nested_key == "summary")
        update_summary.append(part.data(), part.size());
    }
    return true;
  }
  bool on_string(boost::json::string_view p, std::size_t n,
                 boost::system::error_code &ec) {
    return on_string_part(p, n, ec);
  }
  bool on_number_part(boost::json::string_view, boost::system::error_code &) {
    return true;
  }
  bool on_int64(std::int64_t, boost::json::string_view,
                boost::system::error_code &) {
    return true;
  }
  bool on_uint64(std::uint64_t, boost::json::string_view,
                 boost::system::error_code &) {
    return true;
  }
  bool on_double(double, boost::json::string_view,
                 boost::system::error_code &) {
    return true;
  }
  bool on_bool(bool, boost::system::error_code &) { return true; }
  bool on_null(boost::system::error_code &) { return true; }
  bool on_comment_part(boost::json::string_view, boost::system::error_code &) {
    return false;
  }
  bool on_comment(boost::json::string_view, boost::system::error_code &) {
    return false;
  }
};
} // namespace

bool PublicResponseEnabled(const PlaneInteractionResolution &r) {
  return r.desired_state.interaction &&
         r.desired_state.interaction->response_protocol == "public-v1";
}

std::optional<InteractionValidationError>
PreparePublicResponse(const PlaneInteractionResolution &r,
                      InteractionRequestContext *c) {
  if (!PublicResponseEnabled(r))
    return std::nullopt;
  try {
    const auto features = ResponseFeatures(r);
    for (const auto *name :
         {"action_explanations", "thinking", "reasoning_summaries"})
      if (features.at(name).at("enabled") == true &&
          features.at(name).at("supported") == false)
        return InteractionValidationError{
            "response_feature_unavailable",
            features.at(name).at("reason").get<std::string>()};
    const auto &id = r.desired_state.interaction->response_skill_id;
    if (!r.desired_state.skills || !r.desired_state.skills->enabled ||
        std::find(r.desired_state.skills->factory_skill_ids.begin(),
                  r.desired_state.skills->factory_skill_ids.end(),
                  id) == r.desired_state.skills->factory_skill_ids.end())
      throw std::invalid_argument("response Skill not attached");
    naim::ControllerStore store(r.db_path);
    const auto skill = store.LoadSkillsFactorySkill(id);
    const auto current =
        skill && skill->current_version > 0 && skill->blocked_reason.empty()
            ? store.LoadSkillVersion(id, skill->current_version)
            : std::nullopt;
    const auto binding =
        store.LoadPlaneSkillBinding(r.desired_state.plane_name, id);
    // The response Skill is prompt text: an available instructions version.
    if (!current || current->kind != "instructions" || current->usage.empty() ||
        (binding && !binding->enabled))
      throw std::invalid_argument("response Skill unavailable");
    for (const auto &tool : c->payload.value("tools", Json::array())) {
      const auto name = tool.at("function").at("name").get<std::string>();
      if (name == "finish_response" || name == "append_response" ||
          name == "report_progress")
        return InteractionValidationError{
            "reserved_response_tool",
            "Public response tools are owned by the plane"};
      const auto &parameters = tool.at("function").at("parameters");
      if (!parameters.is_object() || parameters.value("type", "") != "object" ||
          (parameters.contains("properties") &&
           !parameters.at("properties").is_object()) ||
          (parameters.contains("required") &&
           !parameters.at("required").is_array()) ||
          parameters.value("properties", Json::object())
              .contains(kPublicUpdateKey))
        throw std::invalid_argument("application tool schema");
    }
    if (c->payload.contains("response_format"))
      return InteractionValidationError{
          "response_contract_conflict",
          "Use application_result_schema with public-v1"};
    const auto schema =
        c->payload.value("application_result_schema",
                         Json{{"type", "object"}, {"maxProperties", 0}});
    if (!schema.is_object() || schema.dump().size() > 32768)
      throw std::invalid_argument("schema");
    nlohmann::json_schema::json_validator validator;
    validator.set_root_schema(FinishSchema(schema));
  } catch (const std::exception &) {
    return InteractionValidationError{
        "public_response_configuration",
        "Check the response Skill binding and application result schema"};
  }
  return std::nullopt;
}

InteractionSessionResult ExecutePublicResponseWithRunner(
    const PlaneInteractionResolution &resolution,
    const InteractionRequestContext &context,
    const ResolvedInteractionPolicy &policy, const PublicResponseRunner &run,
    const InteractionStreamSegmentExecutor::SendEventFn &send) {
  InteractionSessionResult result;
  result.session_id = context.conversation_session_id.empty()
                          ? context.request_id
                          : context.conversation_session_id;
  result.skill_authoring = context.skill_authoring_notices;
  // The finished background skill creation jobs of the session.
  const auto add_skill_authoring = [&] {
    if (!result.skill_authoring.empty())
      result.public_response["skill_authoring"] = result.skill_authoring;
  };
  Json continuation = Json::array();
  auto payload = context.payload;
  payload.erase("thinking_token_budget");
  const auto features = ResponseFeatures(resolution);
  const bool streaming = features.at("response_streaming").at("effective");
  const bool explanations = features.at("action_explanations").at("effective");
  const bool summaries = features.at("reasoning_summaries").at("effective");
  auto schema = FinishSchema(
      payload.value("application_result_schema",
                    Json{{"type", "object"}, {"maxProperties", 0}}),
      summaries);
  // Without an application result schema the result is always {}: a model
  // that fills it anyway does not fail the response.
  const bool result_requested = payload.contains("application_result_schema");
  auto append_schema = AppendSchema(summaries);
  const auto language =
      ControllerLanguageSupport::ResolveInteractionPreferredLanguage(
          resolution.desired_state, payload);
  if (language) {
    schema["properties"]["language"] = {{"type", "string"},
                                        {"const", *language}};
    schema["required"].push_back("language");
    append_schema["properties"]["language"] = {{"type", "string"},
                                               {"const", *language}};
    append_schema["required"].push_back("language");
  }
  payload.erase("application_result_schema");
  auto tools = payload.value("tools", Json::array());
  const std::size_t application_tool_count = tools.size();
  const auto progress_schema = ProgressSchema(explanations, summaries);
  auto model_schema = schema;
  // vLLM is slow with a large maxLength on a tool string. Keep the limit in
  // the Controller validator, which checks the completed response.
  model_schema["properties"]["text"].erase("maxLength");
  tools.push_back(Function("finish_response", model_schema));
  auto model_append_schema = append_schema;
  model_append_schema["properties"]["text"].erase("maxLength");
  tools.push_back(Function("append_response", model_append_schema));
  Json public_updates = Json::array();
  payload["tools"] = tools;
  // Every public-v1 turn must use a schema-checked response or application
  // tool.
  payload["tool_choice"] = "required";
  // A valid action explanation in the supplied continuation satisfies the
  // requirement on later application-owned tool rounds.
  bool progress_reported = false;
  // Only the rounds after the last user message belong to this turn.
  const auto messages = payload.value("messages", Json::array());
  auto turn_start = messages.begin();
  for (auto it = messages.begin(); it != messages.end(); ++it)
    if (it->is_object() && it->value("role", "") == "user")
      turn_start = it + 1;
  for (auto it = turn_start; it != messages.end(); ++it) {
    const auto &message = *it;
    if (!message.is_object() || message.value("role", "") != "assistant")
      continue;
    for (const auto &call : message.value("tool_calls", Json::array()))
      if (call.value("function", Json::object()).value("name", "") ==
          "report_progress") {
        const auto args =
            Json::parse(call.at("function").value("arguments", std::string{}),
                        nullptr, false);
        if (!args.is_object())
          continue;
        try {
          Validate(ProgressSchema(true, false), args);
          progress_reported = true;
        } catch (const std::exception &) {
          // Only a valid action explanation satisfies the required phase.
        }
      }
  }
  const bool action_explanation_needed =
      explanations && !progress_reported &&
      !context.payload.value("tools", Json::array()).empty();
  if (explanations)
    for (std::size_t index = 0; index < application_tool_count; ++index)
      tools[index] =
          ApplicationToolWithUpdate(tools[index], action_explanation_needed);
  payload["tools"] = tools;
  bool force_progress_next = false;
  bool fallback_used = false;
  std::string accepted_text;
  int model_call_index = 0;
  int retry_count = 0;
  bool reasoning_recovery = false;
  bool force_append_retry = false;
  bool force_finish_retry = false;
  std::uint64_t seq = 0;
  const auto started = Clock::now();
  auto emit = [&](const std::string &name, Json value) {
    value["protocol"] = "public-v1";
    value["request_id"] = context.request_id;
    value["interaction_profile"] =
        (resolution.status_payload.is_object()
             ? resolution.status_payload.value("interaction_profile", "")
             : "");
    value["interaction_profile_revision"] =
        resolution.status_payload.is_object()
            ? resolution.status_payload.value("interaction_profile_revision",
                                              "")
            : "";
    value["usage"] = {{"prompt_tokens", result.total_prompt_tokens},
                      {"completion_tokens", result.total_completion_tokens}};
    value["seq"] = ++seq;
    value["elapsed_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(
                              Clock::now() - started)
                              .count();
    value["timestamp_ms"] =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    if (send && !send(name, value))
      throw ResponseError("response_delivery_failed");
  };
  auto publish_progress = [&](const Json &args) {
    const auto kind = args.at("kind").get<std::string>();
    Json update = {{"source", "assistant"},
                   {"kind", kind},
                   {"summary", args.at("summary")}};
    public_updates.push_back(update);
    emit(kind == "action_explanation" ? "response.explanation"
                                      : "response.reasoning_summary",
         update);
    if (kind == "action_explanation")
      progress_reported = true;
  };
  auto application_tool_allowed = [&](const std::string &name) {
    for (const auto &tool : context.payload.value("tools", Json::array()))
      if (tool.at("function").value("name", "") == name)
        return true;
    return false;
  };
  std::optional<PlaneToolsLoop> plane;
  if (context.plane_tools)
    plane.emplace(context.plane_tools, [&](const Json &event) {
      Json progress = event;
      progress["source"] = "runtime";
      emit("response.progress", progress);
    });
  // The client answers the calls of `message` after the continuation.
  auto tool_required = [&](const Json &message) {
    result.assistant_message = message;
    result.completion_status = "tool_required";
    result.stop_reason = "tool_calls";
    result.continuation_messages = continuation;
    result.public_response = {{"protocol", "public-v1"},
                              {"request_id", context.request_id},
                              {"completion_status", "tool_required"},
                              {"message", message},
                              {"continuation_messages", continuation}};
    result.public_response["response_features"] = features;
    result.public_response["public_updates"] = public_updates;
    add_skill_authoring();
    emit("response.tool_required", result.public_response);
    return result;
  };
  try {
    emit("response.started",
         {{"source", "runtime"}, {"response_features", features}});
    emit("response.progress",
         {{"source", "runtime"}, {"phase", "context_ready"}});
    if (plane) {
      if (const auto client = plane->Begin(&payload)) {
        continuation.push_back(*client);
        return tool_required(*client);
      }
    }
    const int max_rounds =
        std::min(16, std::max(1, policy.policy.max_continuations + 1));
    for (int round = 0; round < max_rounds;) {
      bool segment_recorded = false;
      bool streamed_current_text = false;
      // The final answer broke its schema (not an update, a part or a limit).
      bool final_schema_invalid = false;
      int text_tool_index = -1;
      try {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() -
                                                                  started)
                .count();
        if (elapsed >= policy.policy.max_elapsed_time_ms)
          throw ResponseError("response_deadline");
        const int remaining = policy.policy.max_total_completion_tokens -
                              result.total_completion_tokens;
        if (remaining <= 0)
          throw ResponseError("response_budget");
        const bool require_action = force_progress_next;
        const auto round_progress_schema =
            require_action ? ProgressSchema(true, false) : progress_schema;
        if (!require_action && payload["tools"].back()["function"].value(
                                   "name", "") == "report_progress")
          payload["tools"].erase(payload["tools"].end() - 1);
        if (progress_reported)
          for (std::size_t index = 0; index < application_tool_count; ++index) {
            auto &parameters =
                payload["tools"][index]["function"]["parameters"];
            if (!parameters.contains("required"))
              continue;
            auto &required = parameters["required"];
            if (required.is_array())
              required.erase(std::remove(required.begin(), required.end(),
                                         kPublicUpdateKey),
                             required.end());
          }
        if (plane)
          plane->ApplyTools(&payload["tools"], application_tool_count);
        if (require_action)
          payload["tools"].push_back(
              Function("report_progress", round_progress_schema));
        // A call that must come next is forced with "required" and a tool
        // list of only that tool. Some engines (llama.cpp) accept only a
        // string tool_choice and ignore a named one.
        const char *forced = require_action       ? "report_progress"
                             : force_append_retry ? "append_response"
                             : force_finish_retry ? "finish_response"
                                                  : nullptr;
        payload["tool_choice"] = "required";
        payload["parallel_tool_calls"] = false;
        payload["max_tokens"] = std::min(policy.policy.max_tokens, remaining);
        payload.erase("thinking_token_budget");
        if (reasoning_recovery && policy.policy.thinking_enabled &&
            resolution.desired_state.inference.runtime_engine == "vllm" &&
            resolution.desired_state.inference.reasoning_parser == "qwen3") {
          const int budget =
              payload.at("max_tokens").get<int>() / (retry_count >= 2 ? 4 : 2);
          if (budget > 0)
            payload["thinking_token_budget"] = budget;
        }
        payload["max_elapsed_time_ms"] =
            policy.policy.max_elapsed_time_ms - elapsed;
        std::array<std::string, 2> streamed_names, streamed_arguments;
        boost::json::parse_options options;
        options.max_depth = 32;
        boost::json::basic_parser<TextHandler> app_parser(options);
        std::size_t app_parsed_bytes = 0;
        bool embedded_update_published = false;
        std::vector<Json> pending_updates;
        const auto stage_update = [&](const Json &update) {
          pending_updates.push_back(update);
          embedded_update_published = true;
        };
        const auto publish_staged_updates = [&] {
          for (const auto &update : pending_updates)
            publish_progress(update);
          pending_updates.clear();
        };
        app_parser.handler().emit = [](const std::string &) {};
        if (explanations)
          app_parser.handler().emit_update = [&](const Json &update) {
            Validate(ProgressSchema(true, false), update);
            stage_update(update);
          };
        bool saw_tool_delta = false;
        bool saw_second_call = false;
        bool paired_progress_published = false;
        boost::json::basic_parser<TextHandler> parser(options);
        parser.handler().emit = [&](const std::string &text) {
          if (streaming) {
            streamed_current_text = true;
            emit("response.delta", {{"source", "assistant"}, {"delta", text}});
          }
        };
        if (summaries)
          parser.handler().emit_update = [&](const Json &update) {
            Validate(ProgressSchema(false, true), update);
            stage_update(update);
          };
        std::size_t parsed_bytes = 0;
        auto parse_finish = [&](bool more) {
          if (text_tool_index < 0 ||
              (text_tool_index == 1 && !paired_progress_published))
            return;
          if (require_action)
            throw ResponseError("response_action_explanation_required");
          const auto &arguments = streamed_arguments.at(text_tool_index);
          boost::system::error_code ec;
          auto used = parser.write_some(more, arguments.data() + parsed_bytes,
                                        arguments.size() - parsed_bytes, ec);
          parsed_bytes += used;
          if (ec ||
              (!more && (!parser.done() || parsed_bytes != arguments.size())))
            throw ResponseError("response_json_invalid");
        };
        auto maybe_publish_paired_progress = [&] {
          if (paired_progress_published ||
              streamed_names[0] != "report_progress")
            return;
          const auto &terminal = streamed_names[1];
          if (terminal != "finish_response" && terminal != "append_response" &&
              !application_tool_allowed(terminal))
            return;
          const auto args = Json::parse(streamed_arguments[0], nullptr, false);
          if (!args.is_object())
            return;
          try {
            Validate(round_progress_schema, args);
          } catch (const std::exception &) {
            return;
          }
          if (terminal != "finish_response" && action_explanation_needed &&
              !progress_reported && args.at("kind") != "action_explanation")
            return;
          pending_updates.push_back(args);
          paired_progress_published = true;
        };
        auto request = payload;
        if (forced) {
          Json only = Json::array();
          for (const auto &tool : payload.at("tools"))
            if (tool.at("function").value("name", "") == forced)
              only.push_back(tool);
          request["tools"] = std::move(only);
        }
        const auto segment = run(
            request, model_call_index++,
            [&](const std::string &event, const Json &value) {
              if (event == "progress" && value.value("phase", "") == "model")
                emit("response.progress",
                     {{"source", "runtime"}, {"phase", "model"}});
              if (event == "delta" && value.contains("tool_calls")) {
                for (const auto &call : value.at("tool_calls")) {
                  const int index = call.value("index", -1);
                  if (index < 0 || index > 1)
                    throw ResponseError("parallel_response_tools");
                  if (saw_second_call && index == 0)
                    throw ResponseError("response_tool_order");
                  saw_second_call = saw_second_call || index == 1;
                  saw_tool_delta = true;
                  const auto function = call.value("function", Json::object());
                  if (function.is_null())
                    continue;
                  if (!function.is_object())
                    throw ResponseError("response_tool_contract");
                  const auto append = [&](const char *key,
                                          std::string &target) {
                    const auto field = function.find(key);
                    if (field == function.end() || field->is_null())
                      return;
                    if (!field->is_string())
                      throw ResponseError("response_tool_contract");
                    target += field->get<std::string>();
                  };
                  append("name", streamed_names.at(index));
                  append("arguments", streamed_arguments.at(index));
                  if (streamed_arguments.at(index).size() > kArgumentLimit ||
                      streamed_names.at(index).size() > 128)
                    throw ResponseError("response_limit");
                  maybe_publish_paired_progress();
                  if (index == 0 &&
                      application_tool_allowed(streamed_names[0])) {
                    const auto &arguments = streamed_arguments[0];
                    boost::system::error_code ec;
                    app_parsed_bytes += app_parser.write_some(
                        true, arguments.data() + app_parsed_bytes,
                        arguments.size() - app_parsed_bytes, ec);
                    if (ec)
                      throw ResponseError("response_json_invalid");
                  }
                  if (streamed_names.at(index) == "finish_response" ||
                      streamed_names.at(index) == "append_response")
                    text_tool_index = index;
                  parse_finish(true);
                }
              }
              return true;
            });
        result.model = segment.model;
        result.segments.push_back(segment.summary);
        result.total_completion_tokens += segment.summary.completion_tokens;
        result.total_prompt_tokens += segment.summary.prompt_tokens;
        result.total_tokens += segment.summary.total_tokens;
        result.total_latency_ms += segment.summary.latency_ms;
        segment_recorded = true;
        Json message = {{"role", "assistant"},
                        {"content", nullptr},
                        {"tool_calls", segment.assistant_message.value(
                                           "tool_calls", Json::array())}};
        if (segment.summary.finish_reason == "length")
          throw ResponseError("response_truncated");
        const auto calls = message.value("tool_calls", Json::array());
        if (!calls.is_array() || calls.empty() || calls.size() > 2 ||
            (require_action && calls.size() != 1))
          throw ResponseError("response_tool_contract");
        std::array<std::string, 2> names, arguments;
        std::array<Json, 2> args;
        std::set<std::string> call_ids;
        for (std::size_t index = 0; index < calls.size(); ++index) {
          const auto &call = calls.at(index);
          if (call.value("type", "") != "function" || !call.contains("id") ||
              !call.at("id").is_string() ||
              call.at("id").get<std::string>().empty() ||
              !call_ids.insert(call.at("id").get<std::string>()).second)
            throw ResponseError("response_tool_contract");
          const auto &function = call.at("function");
          names[index] = function.at("name").get<std::string>();
          arguments[index] = function.at("arguments").get<std::string>();
          if (names[index].size() > 128 ||
              arguments[index].size() > kArgumentLimit)
            throw ResponseError("response_limit");
          if (saw_tool_delta && (streamed_names[index] != names[index] ||
                                 streamed_arguments[index] != arguments[index]))
            throw ResponseError("response_stream_mismatch");
          args[index] = Json::parse(arguments[index], nullptr, false);
        }
        const bool paired = calls.size() == 2;
        const std::size_t terminal = paired ? 1 : 0;
        if (paired && names[0] != "report_progress")
          throw ResponseError("parallel_response_tools");
        if (paired && names[1] == "report_progress")
          throw ResponseError("parallel_response_tools");
        if (require_action && names[0] != "report_progress")
          throw ResponseError("response_action_explanation_required");
        if (plane && IsReservedPlaneToolName(names[terminal])) {
          if (args[terminal].is_discarded())
            throw ResponseError("response_json_invalid");
          Json progress_accepted;
          if (paired) {
            Validate(round_progress_schema, args[0]);
            pending_updates.push_back(args[0]);
            progress_accepted = {{"role", "tool"},
                                 {"tool_call_id", calls.at(0).at("id")},
                                 {"content", "{\"accepted\":true}"}};
          }
          publish_staged_updates();
          Json plane_message = message;
          plane_message["tool_calls"] = Json::array({calls.at(terminal)});
          auto plane_round = plane->Execute(plane_message);
          if (plane_round.step == PlaneToolsLoop::Step::kLimit)
            throw ResponseError("plane_round_limit");
          if (plane_round.step == PlaneToolsLoop::Step::kClient) {
            Json client_view = message;
            client_view["tool_calls"][terminal] =
                plane_round.client_message.at("tool_calls").at(0);
            continuation.push_back(client_view);
            if (paired)
              continuation.push_back(progress_accepted);
            return tool_required(client_view);
          }
          continuation.push_back(message);
          payload["messages"].push_back(message);
          if (paired) {
            continuation.push_back(progress_accepted);
            payload["messages"].push_back(progress_accepted);
          }
          for (const auto &tool_result : plane_round.results) {
            continuation.push_back(tool_result);
            payload["messages"].push_back(tool_result);
          }
          force_append_retry = false;
          force_finish_retry = false;
          retry_count = 0;
          continue;
        }
        const bool application_call = application_tool_allowed(names[terminal]);
        if (!application_call && names[terminal] != "finish_response" &&
            names[terminal] != "append_response" &&
            names[terminal] != "report_progress")
          throw ResponseError("response_tool_not_allowed");
        if (application_call && !accepted_text.empty())
          throw ResponseError("response_tool_contract");
        bool valid_progress = false;
        if (names[0] == "report_progress" && !args[0].is_discarded()) {
          try {
            Validate(round_progress_schema, args[0]);
            valid_progress = true;
          } catch (const std::exception &) {
            // An invalid first explanation may be retried before an app action.
          }
        }
        if (args[terminal].is_discarded())
          throw ResponseError("response_json_invalid");
        if (application_call && args[terminal].contains(kPublicUpdateKey)) {
          if (!explanations)
            throw ResponseError("response_progress_invalid");
          Validate(ProgressSchema(true, false),
                   args[terminal].at(kPublicUpdateKey));
          if (!embedded_update_published && !paired_progress_published) {
            stage_update(args[terminal].at(kPublicUpdateKey));
          }
        }
        const bool pending_action = std::any_of(
            pending_updates.begin(), pending_updates.end(),
            [](const Json &update) {
              return update.value("kind", "") == "action_explanation";
            });
        const bool missing_action =
            application_call && action_explanation_needed &&
            !progress_reported && !pending_action &&
            (!paired || !valid_progress ||
             args[0].at("kind") != "action_explanation");
        if (missing_action && !require_action && !fallback_used) {
          fallback_used = true;
          force_progress_next = true;
          ++round;
          continue;
        }
        if (missing_action)
          throw ResponseError("response_action_explanation_required");
        if (names[0] == "report_progress" && !valid_progress)
          throw ResponseError("response_progress_invalid");
        if (paired && !paired_progress_published)
          pending_updates.push_back(args[0]);
        if (names[terminal] == "finish_response") {
          if (!result_requested && args[terminal].is_object())
            args[terminal]["result"] = Json::object();
          try {
            Validate(schema, args[terminal]);
          } catch (const ResponseError &) {
            final_schema_invalid = true;
            throw;
          }
          if (!saw_tool_delta) {
            streamed_names[terminal] = names[terminal];
            streamed_arguments[terminal] = arguments[terminal];
          }
          text_tool_index = static_cast<int>(terminal);
          parse_finish(false);
          const auto final_text = args[terminal].at("text").get<std::string>();
          if (final_text != parser.handler().text)
            throw ResponseError("response_text_mismatch");
          result.content = accepted_text + final_text;
          if (result.content.size() > kTextLimit ||
              Utf8Codepoints(result.content) > kPublicTextMaxLength)
            throw ResponseError("response_limit");
          publish_staged_updates();
          result.assistant_message = {{"role", "assistant"},
                                      {"content", result.content}};
          result.completion_status = "completed";
          result.stop_reason = "stop";
          // A finished response has no hidden rounds for the client.
          result.public_response = {{"protocol", "public-v1"},
                                    {"request_id", context.request_id},
                                    {"completion_status", "completed"},
                                    {"text", result.content},
                                    {"result", args[terminal].at("result")},
                                    {"message", result.assistant_message}};
          result.public_response["response_features"] = features;
          result.public_response["public_updates"] = public_updates;
          add_skill_authoring();
          emit("response.completed", result.public_response);
          return result;
        }
        if (names[terminal] == "append_response") {
          if (args[terminal].contains("text") &&
              args[terminal].at("text").is_string() &&
              Utf8Codepoints(args[terminal].at("text").get<std::string>()) >
                  kPublicChunkMaxLength)
            throw ResponseError("response_chunk_limit");
          Validate(append_schema, args[terminal]);
          if (!saw_tool_delta) {
            streamed_names[terminal] = names[terminal];
            streamed_arguments[terminal] = arguments[terminal];
          }
          text_tool_index = static_cast<int>(terminal);
          parse_finish(false);
          const auto chunk = args[terminal].at("text").get<std::string>();
          if (chunk != parser.handler().text)
            throw ResponseError("response_text_mismatch");
          if (accepted_text.size() + chunk.size() > kTextLimit ||
              Utf8Codepoints(accepted_text) + Utf8Codepoints(chunk) >
                  kPublicTextMaxLength)
            throw ResponseError("response_limit");
          publish_staged_updates();
          accepted_text += chunk;
          continuation.push_back(message);
          payload["messages"].push_back(message);
          if (paired) {
            Json progress_accepted = {{"role", "tool"},
                                      {"tool_call_id", calls.at(0).at("id")},
                                      {"content", "{\"accepted\":true}"}};
            continuation.push_back(progress_accepted);
            payload["messages"].push_back(progress_accepted);
          }
          Json accepted = {{"role", "tool"},
                           {"tool_call_id", calls.at(terminal).at("id")},
                           {"content", "{\"accepted\":true}"}};
          continuation.push_back(accepted);
          payload["messages"].push_back(accepted);
          force_append_retry = false;
          force_finish_retry = false;
          retry_count = 0;
          ++round;
          continue;
        }
        if (application_call && args[terminal].contains(kPublicUpdateKey)) {
          args[terminal].erase(kPublicUpdateKey);
          message["tool_calls"][terminal]["function"]["arguments"] =
              args[terminal].dump();
        }
        continuation.push_back(message);
        payload["messages"].push_back(message);
        if (names[0] == "report_progress") {
          if (!paired && !paired_progress_published)
            pending_updates.push_back(args[0]);
          publish_staged_updates();
          Json accepted = {{"role", "tool"},
                           {"tool_call_id", calls.at(0).at("id")},
                           {"content", "{\"accepted\":true}"}};
          continuation.push_back(accepted);
          payload["messages"].push_back(accepted);
          if (!paired) {
            force_progress_next = false;
            force_append_retry = false;
            force_finish_retry = false;
            retry_count = 0;
            ++round;
            continue;
          }
        }
        if (!application_call)
          throw ResponseError("response_tool_not_allowed");
        publish_staged_updates();
        return tool_required(message);
      } catch (const std::exception &error) {
        const auto *response_error =
            dynamic_cast<const ResponseError *>(&error);
        const auto *json_error = dynamic_cast<const Json::exception *>(&error);
        if (!response_error && !json_error)
          throw;
        const std::string_view code =
            json_error ? "response_tool_contract" : response_error->what();
        const bool retryable_model_output =
            code == "response_truncated" || code == "response_tool_contract" ||
            code == "response_json_invalid" || final_schema_invalid ||
            code == "response_chunk_limit" ||
            code == "parallel_response_tools" ||
            code == "response_tool_order" ||
            code == "response_tool_not_allowed";
        if (retryable_model_output && !segment_recorded)
          result.total_completion_tokens += payload.value("max_tokens", 0);
        if (streamed_current_text && streaming)
          emit("response.reset", {{"source", "runtime"},
                                  {"text", accepted_text},
                                  {"attempt", retry_count + 1},
                                  {"reason", std::string(code)}});
        if (!retryable_model_output || retry_count >= kMaxModelRetries)
          throw;
        ++retry_count;
        if (code == "response_truncated")
          reasoning_recovery = true;
        // A final answer that breaks its schema is asked again as a final
        // answer; a cut or broken text continues with a bounded part.
        force_append_retry =
            !final_schema_invalid && (!accepted_text.empty() || text_tool_index >= 0);
        force_finish_retry =
            !force_append_retry && (final_schema_invalid || application_tool_count == 0);
        continue;
      }
    }
    throw ResponseError("response_budget");
  } catch (const std::exception &error) {
    result.completion_status = "failed";
    const auto *upstream =
        dynamic_cast<const InteractionUpstreamHttpError *>(&error);
    result.stop_reason = upstream ? upstream->code()
                         : dynamic_cast<const ResponseError *>(&error)
                             ? error.what()
                         : dynamic_cast<const Json::exception *>(&error)
                             ? "response_tool_contract"
                             : "public_response_failed";
    if (std::string_view(error.what()) ==
        "upstream interaction stream ended without completion event")
      result.stop_reason = "response_upstream_incomplete";
    else if (std::string_view(error.what()) ==
             "upstream interaction response ended before headers")
      result.stop_reason = "response_upstream_unavailable";
    else if (std::string_view(error.what()) ==
             "timed out waiting for hostd runtime stream")
      result.stop_reason = "response_upstream_timeout";
    result.public_response = {{"protocol", "public-v1"},
                              {"request_id", context.request_id},
                              {"completion_status", "failed"},
                              {"error", {{"code", result.stop_reason}}}};
    result.public_response["error"]["retryable"] = false;
    if (upstream)
      result.public_response["error"]["details"] = upstream->details();
    result.public_response["response_features"] = features;
    result.public_response["public_updates"] = public_updates;
    add_skill_authoring();
    emit("response.failed", result.public_response);
    return result;
  }
}
InteractionSessionResult ExecutePublicResponse(
    const PlaneInteractionResolution &resolution,
    const InteractionRequestContext &context,
    const ResolvedInteractionPolicy &policy,
    const InteractionStreamSegmentExecutor &executor,
    const InteractionStreamSegmentExecutor::SendEventFn &send) {
  return ExecutePublicResponseWithRunner(
      resolution, context, policy,
      [&](const Json &payload, int round, const auto &events) {
        auto segment_policy = policy;
        segment_policy.policy.max_tokens = payload.at("max_tokens").get<int>();
        if (payload.contains("thinking_token_budget"))
          segment_policy.policy.thinking_token_budget =
              payload.at("thinking_token_budget").get<int>();
        segment_policy.policy.max_elapsed_time_ms =
            payload.at("max_elapsed_time_ms").get<int>();
        return executor.Execute(
            resolution, context, segment_policy,
            context.conversation_session_id.empty()
                ? context.request_id
                : context.conversation_session_id,
            context.request_id, payload, round,
            [](const std::string &, const std::string &) { return true; },
            events);
      },
      send);
}
} // namespace naim::controller
