#include "interaction/provided_context_policy.h"

#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>

namespace naim::controller {
namespace {
using nlohmann::json;

void Require(bool value, const std::string &field, const char *reason) {
  if (!value)
    throw std::invalid_argument(field + ": " + reason);
}

void ValidateContent(const json &content, const std::string &field) {
  if (content.is_string() || content.is_null())
    return;
  Require(content.is_array(), field, "expected text, inline parts or null");
  for (const auto &part : content) {
    Require(part.is_object(), field, "expected an inline content part");
    const auto type = part.value("type", json{});
    if (type == "text") {
      Require(part.size() == 2 && part.contains("text") &&
                  part.at("text").is_string(),
              field, "invalid text part");
    } else if (type == "image_url") {
      Require(part.size() == 2 && part.contains("image_url") &&
                  part.at("image_url").is_object(),
              field, "invalid image part");
      const auto &image = part.at("image_url");
      Require(image.contains("url") && image.at("url").is_string(), field,
              "missing inline image data");
      for (const auto &item : image.items())
        Require(item.key() == "url" || item.key() == "detail", field,
                "unsupported image field");
      const auto &url = image.at("url").get_ref<const std::string &>();
      const auto base64 = url.find(";base64,");
      Require(url.starts_with("data:image/") && base64 != std::string::npos &&
                  base64 + 8 < url.size(),
              field,
              "supply inline image bytes; external image lookup is disabled");
      if (image.contains("detail"))
        Require(image.at("detail") == "auto" || image.at("detail") == "low" ||
                    image.at("detail") == "high",
                field, "invalid image detail");
    } else {
      throw std::invalid_argument(field + ": unsupported inline content type");
    }
  }
}

void ValidateMessages(const json &messages) {
  Require(messages.is_array() && !messages.empty(), "messages",
          "supply an explicit transcript");
  std::set<std::string> pending;
  for (std::size_t i = 0; i < messages.size(); ++i) {
    const auto &message = messages.at(i);
    const auto field = "messages[" + std::to_string(i) + "]";
    Require(message.is_object(), field, "expected a message object");
    const auto role = message.value("role", json{});
    Require(role == "system" || role == "developer" || role == "user" ||
                role == "assistant" || role == "tool",
            field, "unsupported role");
    for (const auto &item : message.items())
      Require(item.key() == "role" || item.key() == "content" ||
                  item.key() == "name" || item.key() == "tool_calls" ||
                  item.key() == "tool_call_id",
              field, "unsupported message field");
    if (message.contains("name"))
      Require(message.at("name").is_string(), field, "invalid message name");
    if (message.contains("content"))
      ValidateContent(message.at("content"), field + ".content");
    else
      Require(role == "assistant" && message.contains("tool_calls"), field,
              "missing content");
    if (role == "tool") {
      Require(message.contains("tool_call_id") &&
                  message.at("tool_call_id").is_string(),
              field, "missing tool call identity");
      Require(pending.erase(message.at("tool_call_id").get<std::string>()) == 1,
              field, "tool result has no pending call or repeats a result");
    } else
      Require(!message.contains("tool_call_id"), field,
              "tool_call_id requires the tool role");
    if (!message.contains("tool_calls"))
      continue;
    const auto &calls = message.at("tool_calls");
    Require(role == "assistant" && calls.is_array() && !calls.empty(), field,
            "invalid tool call batch");
    for (const auto &call : calls) {
      Require(call.is_object() && call.size() == 3 && call.contains("id") &&
                  call.at("id").is_string() &&
                  !call.at("id").get_ref<const std::string &>().empty() &&
                  call.value("type", json{}) == "function" &&
                  call.contains("function") && call.at("function").is_object(),
              field, "invalid function call");
      const auto &function = call.at("function");
      Require(function.size() == 2 && function.contains("name") &&
                  function.at("name").is_string() &&
                  !function.at("name").get_ref<const std::string &>().empty() &&
                  function.contains("arguments") &&
                  function.at("arguments").is_string(),
              field, "expected a function name and literal arguments string");
      Require(pending.insert(call.at("id").get<std::string>()).second, field,
              "call identity is already pending");
    }
  }
  Require(pending.empty(), "messages",
          "supply a result for each pending tool call before inference");
}

void ValidateTools(const json &payload) {
  if (payload.contains("tools")) {
    const auto &tools = payload.at("tools");
    Require(tools.is_array(), "tools", "expected a tool array");
    for (std::size_t i = 0; i < tools.size(); ++i) {
      const auto &tool = tools.at(i);
      const auto field = "tools[" + std::to_string(i) + "]";
      Require(tool.is_object() && tool.value("type", json{}) == "function" &&
                  tool.contains("function") && tool.at("function").is_object(),
              field, "expected a function descriptor");
      const auto &function = tool.at("function");
      Require(function.contains("name") && function.at("name").is_string() &&
                  !function.at("name").get_ref<const std::string &>().empty(),
              field, "expected a function name");
      if (function.contains("parameters"))
        Require(function.at("parameters").is_object(), field,
                "expected a parameter schema object");
      if (function.contains("description"))
        Require(function.at("description").is_string(), field,
                "expected a description string");
      if (function.contains("strict"))
        Require(function.at("strict").is_boolean(), field,
                "expected a boolean strict flag");
    }
  }
  if (payload.contains("tool_choice")) {
    const auto &choice = payload.at("tool_choice");
    const bool named =
        choice.is_object() && choice.value("type", json{}) == "function" &&
        choice.contains("function") && choice.at("function").is_object() &&
        choice.at("function").contains("name") &&
        choice.at("function").at("name").is_string() &&
        !choice.at("function")
             .at("name")
             .get_ref<const std::string &>()
             .empty();
    Require(choice == "auto" || choice == "none" || choice == "required" ||
                named,
            "tool_choice", "expected auto, none, required or a function name");
  }
  if (payload.contains("parallel_tool_calls"))
    Require(payload.at("parallel_tool_calls").is_boolean(),
            "parallel_tool_calls", "expected a boolean");
}
} // namespace

void ProvidedContextPolicy::ValidateControllerPayload(const json &payload) const {
  if (!payload.is_object()) {
    Validate(payload);
    return;
  }
  auto client_fields = payload;
  for (const auto &item : payload.items()) {
    const auto &key = item.key();
    if (key.starts_with("_naim") || key.starts_with("__naim"))
      client_fields.erase(key);
  }
  Validate(client_fields);
}

bool ProvidedContextPolicy::IsProvidedOnly(const json &payload) const {
  return payload.is_object() &&
         payload.value("context_mode", json{}) == "provided_only";
}

void ProvidedContextPolicy::Validate(const json &payload) const {
  if (!payload.is_object() || !payload.contains("context_mode"))
    return;
  Require(IsProvidedOnly(payload), "context_mode", "unsupported context mode");
  static const std::set<std::string> fields{"context_mode",
                                            "messages",
                                            "model",
                                            "temperature",
                                            "top_p",
                                            "max_tokens",
                                            "max_completion_tokens",
                                            "response_format",
                                            "chat_template_kwargs",
                                            "reasoning_effort",
                                            "presence_penalty",
                                            "frequency_penalty",
                                            "seed",
                                            "stop",
                                            "top_k",
                                            "min_p",
                                            "repetition_penalty",
                                            "stream",
                                            "stream_options",
                                            "store",
                                            "web_lookup_disabled",
                                            "tools",
                                            "tool_choice",
                                            "parallel_tool_calls",
                                            "interaction_profile",
                                            "reasoning_mode",
                                            "include_reasoning",
                                            // Program skills: the plane tools
                                            // of the client executor.
                                            "naim_ctx",
                                            "skill_ids",
                                            // The program skills that a
                                            // managed caller pinned.
                                            "program_skill_ids"};
  for (const auto &item : payload.items())
    Require(fields.contains(item.key()), item.key(),
            "unsupported field in provided-only context");
  Require(
      payload.value("store", json{}) == false &&
          payload.value("web_lookup_disabled", json{}) == true,
      "context_mode",
      "require store=false and web_lookup_disabled=true");
  if (payload.contains("stream"))
    Require(payload.at("stream").is_boolean(), "stream", "expected a boolean");
  // skill_ids names attached instructions skills; it is not a private
  // reference, so only short ids are allowed.
  if (payload.contains("skill_ids")) {
    const auto &ids = payload.at("skill_ids");
    bool valid = ids.is_array() && ids.size() <= 64;
    for (const auto &id : valid ? ids : json::array())
      valid = valid && id.is_string() && !id.get_ref<const std::string &>().empty() &&
              id.get_ref<const std::string &>().size() <= 128;
    Require(valid, "skill_ids", "expected at most 64 skill ids");
  }
  if (payload.contains("program_skill_ids")) {
    const auto &ids = payload.at("program_skill_ids");
    bool valid = ids.is_array() && ids.size() <= 8;
    for (const auto &id : valid ? ids : json::array())
      valid = valid && id.is_string() && !id.get_ref<const std::string &>().empty() &&
              id.get_ref<const std::string &>().size() <= 128;
    Require(valid, "program_skill_ids", "expected at most 8 program skill ids");
    Require(!payload.value("stream", false), "program_skill_ids",
            "program skills of a managed request require a nonstreaming request");
  }
  if (payload.contains("naim_ctx"))
    Require(payload.at("naim_ctx").is_object(), "naim_ctx", "expected an object");
  if (payload.contains("interaction_profile")) {
    const auto& profile = payload.at("interaction_profile");
    Require(profile.is_string() && !profile.get_ref<const std::string&>().empty(),
            "interaction_profile", "expected a named profile");
  }
  if (payload.contains("reasoning_mode")) {
    const auto& mode = payload.at("reasoning_mode");
    Require(mode == "instant" || mode == "standard" || mode == "high" ||
                mode == "auto",
            "reasoning_mode", "expected instant, standard, high or auto");
  }
  if (payload.contains("include_reasoning"))
    Require(payload.at("include_reasoning").is_boolean(), "include_reasoning",
            "expected a boolean");
  if (payload.contains("stream_options")) {
    const auto &options = payload.at("stream_options");
    Require(options.is_object() && options.size() == 1 &&
                options.contains("include_usage") &&
                options.at("include_usage").is_boolean(),
            "stream_options", "expected typed include_usage");
  }
  Require(payload.contains("messages"), "messages", "missing transcript");
  ValidateMessages(payload.at("messages"));
  ValidateTools(payload);
}

} // namespace naim::controller
