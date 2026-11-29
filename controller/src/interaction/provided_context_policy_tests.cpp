#include "interaction/provided_context_policy.h"
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace {
using nlohmann::json;
void Expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
json Request() {
  return {{"context_mode", "provided_only"},
          {"store", false},
          {"web_lookup_disabled", true},
          {"messages",
           json::array(
               {{{"role", "system"}, {"content", "Keep exact supplied roles."}},
                {{"role", "user"}, {"content", "Use these observations."}}})}};
}
void Rejected(const json &payload) {
  try {
    naim::controller::ProvidedContextPolicy{}.Validate(payload);
  } catch (const std::invalid_argument &) {
    return;
  }
  throw std::runtime_error("An invalid provided-only request was admitted");
}
json Call(const std::string &id) {
  return {{"id", id},
          {"type", "function"},
          {"function",
           {{"name", "observe"},
            {"arguments", "{\"exact\":\"\\u0061\", \"n\":1.00}"}}}};
}
} // namespace

int provided_context_policy_tests() {
  const naim::controller::ProvidedContextPolicy policy;
  policy.Validate(json{{"messages", json::array()}});
  auto payload = Request();
  policy.Validate(payload);
  auto profiled = payload;
  profiled["interaction_profile"] = "analysis";
  policy.Validate(profiled);
  profiled["interaction_profile"] = 7;
  Rejected(profiled);
  // auto_skills was removed: it is an unsupported field.
  auto removed = payload;
  removed["auto_skills"] = false;
  Rejected(removed);
  for (const auto *field : {"store", "web_lookup_disabled"}) {
    auto invalid = payload;
    invalid.erase(field);
    Rejected(invalid);
    invalid[field] = !payload.at(field).get<bool>();
    Rejected(invalid);
  }
  for (const auto *field :
       {"session_id", "skill_ids", "knowledge_scope_id", "_naim_context",
        "search_query", "requested_urls"}) {
    auto invalid = payload;
    invalid[field] = "untrusted-reference";
    Rejected(invalid);
  }
  // Program skills: explicit instructions skills and the client executor.
  auto skills = payload;
  skills["skill_ids"] = json::array({"maglev-console-task"});
  skills["naim_ctx"] = {{"capabilities", {"files"}}};
  naim::controller::ProvidedContextPolicy{}.Validate(skills);
  for (const auto &bad : {json::array({1}), json::array({""}), json("id")}) {
    auto invalid = skills;
    invalid["skill_ids"] = bad;
    Rejected(invalid);
  }
  skills["naim_ctx"] = "files";
  Rejected(skills);
  // The program skills that a managed caller pinned: at most 8 short ids and
  // only in a nonstreaming request.
  auto programs = payload;
  programs["program_skill_ids"] = json::array({"sampleapp-evidence-digest"});
  naim::controller::ProvidedContextPolicy{}.Validate(programs);
  for (const auto &bad :
       {json::array({1}), json::array({""}), json("sampleapp-evidence-digest"),
        json::array({std::string(129, 'a')}),
        json::array({"a", "b", "c", "d", "e", "f", "g", "h", "i"})}) {
    auto invalid = programs;
    invalid["program_skill_ids"] = bad;
    Rejected(invalid);
  }
  programs["stream"] = true;
  Rejected(programs);
  auto invalid = payload;
  invalid["context_mode"] = "unknown";
  Rejected(invalid);
  invalid = payload;
  invalid["stream_options"] = {{"unknown", true}};
  Rejected(invalid);

  auto &messages = payload["messages"];
  messages.push_back({{"role", "developer"},
                      {"content", "A supplied rule, not backend context."}});
  messages.push_back(
      {{"role", "user"},
       {"content", json::array({{{"type", "text"}, {"text", "Supplied image"}},
                                {{"type", "image_url"},
                                 {"image_url",
                                  {{"url", "data:image/png;base64,aW1hZ2U="},
                                   {"detail", "high"}}}}})}});
  json calls = json::array();
  for (int i = 0; i < 9; ++i)
    calls.push_back(Call("call-" + std::to_string(i)));
  messages.push_back(
      {{"role", "assistant"}, {"content", nullptr}, {"tool_calls", calls}});
  for (int i = 8; i >= 0; --i)
    messages.push_back({{"role", "tool"},
                        {"tool_call_id", "call-" + std::to_string(i)},
                        {"content", "Exact result\n"}});
  messages.push_back({{"role", "assistant"},
                      {"content", nullptr},
                      {"tool_calls", json::array({Call("call-0")})}});
  messages.push_back({{"role", "tool"},
                      {"tool_call_id", "call-0"},
                      {"content", "A later occurrence"}});
  payload["tools"] = json::array(
      {{{"type", "function"},
        {"function",
         {{"name", "observe"}, {"parameters", {{"type", "object"}}}}}}});
  payload["tool_choice"] = "auto";
  payload["parallel_tool_calls"] = true;
  payload["stream"] = true;
  payload["stream_options"] = {{"include_usage", true}};
  payload["include_reasoning"] = true;
  const auto exact = payload.dump();
  policy.Validate(payload);
  Expect(payload.dump() == exact, "Validation changed roles, image, call "
                                  "identity or literal argument bytes");
  for (const auto &tools :
       {json("invalid"), json::object(), json::array({nullptr}),
        json::array({{{"type", "function"}, {"function", "invalid"}}}),
        json::array({{{"type", "function"}, {"function", {{"name", 7}}}}}),
        json::array({{{"type", "function"},
                      {"function",
                       {{"name", "observe"}, {"parameters", "invalid"}}}}})}) {
    invalid = payload;
    invalid["tools"] = tools;
    Rejected(invalid);
  }
  for (const auto &choice :
       {json(7), json("unsupported"), json::array(),
        json{{"type", "function"}, {"function", {{"name", 7}}}}}) {
    invalid = payload;
    invalid["tool_choice"] = choice;
    Rejected(invalid);
  }
  invalid = payload;
  invalid["parallel_tool_calls"] = "true";
  Rejected(invalid);
  invalid = payload;
  invalid["include_reasoning"] = 1;
  Rejected(invalid);
  for (const auto &choice :
       {json("auto"), json("none"), json("required"),
        json{{"type", "function"}, {"function", {{"name", "observe"}}}}}) {
    auto valid = payload;
    valid["tool_choice"] = choice;
    const auto before = valid.dump();
    policy.Validate(valid);
    Expect(valid.dump() == before,
           "Tool validation changed the supplied contract");
  }
  invalid = payload;
  invalid["messages"][3]["content"][1]["image_url"]["url"] =
      "https://example.com/private.png";
  Rejected(invalid);
  invalid = payload;
  invalid["messages"][3]["content"][1]["image_url"]["url"] =
      "file:///etc/passwd";
  Rejected(invalid);
  invalid = payload;
  invalid["messages"].erase(5);
  Rejected(invalid);
  invalid = payload;
  invalid["messages"].push_back(messages.back());
  Rejected(invalid);
  invalid = payload;
  invalid["messages"][4]["tool_calls"].push_back(Call("call-0"));
  Rejected(invalid);
  invalid = payload;
  invalid["messages"][3]["content"][1]["image_url"]["attachment_id"] =
      "backend-file";
  Rejected(invalid);
  std::cout << "Provided context: exact roles, inline image, parallel calls, "
               "reused IDs, no backend references PASS\n";
  return 0;
}
