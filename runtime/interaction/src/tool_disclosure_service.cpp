#include "naim/runtime/interaction/tool_disclosure_service.h"

#include <string>
#include <utility>
#include <unordered_set>

namespace naim::interaction_runtime {
namespace {

using nlohmann::json;

constexpr const char* kSearchTool = "naim_tool_search";

const json* FirstMessage(const json& response) {
  if (!response.is_object() || !response.contains("choices") ||
      !response.at("choices").is_array() || response.at("choices").empty()) {
    return nullptr;
  }
  const auto& choice = response.at("choices").at(0);
  if (!choice.is_object() || !choice.contains("message") ||
      !choice.at("message").is_object()) {
    return nullptr;
  }
  return &choice.at("message");
}

json BridgeDefinition(const json& names) {
  return {{"type", "function"},
          {"function", {{"name", kSearchTool},
                         {"description", "Select the exact names of relevant tools from the available request catalog."},
                         {"parameters", {{"type", "object"},
                                         {"properties", {{"tool_names", {{"type", "array"},
                                                                          {"items", {{"type", "string"}, {"enum", names}}},
                                                                          {"minItems", 1}, {"maxItems", 8}}}}},
                                         {"required", json::array({"tool_names"})}}}}}};
}

}  // namespace

ToolDisclosureService::ToolDisclosureService(json request, bool enabled, int minimum_schema_bytes)
    : original_(std::move(request)), initial_(original_) {
  const auto choice = original_.is_object() ? original_.find("tool_choice") : original_.end();
  // The first disclosure turn is a complete model response. It cannot be
  // forwarded as a live stream without exposing the internal search tool.
  // Keep streaming requests on their direct path until disclosure can proxy
  // incremental deltas and tool calls safely.
  if (original_.is_object() && original_.contains("stream") &&
      original_.at("stream").is_boolean() && original_.at("stream").get<bool>()) return;
  if (!enabled || !original_.is_object() || !original_.contains("tools") ||
      !original_.at("tools").is_array() || original_.at("tools").size() < 2 ||
      original_.at("tools").dump().size() < static_cast<std::size_t>(minimum_schema_bytes) ||
      (choice != original_.end() && (!choice->is_string() || *choice != "auto")) ||
      original_.contains("response_format")) {
    return;
  }
  for (const auto& tool : original_.at("tools")) {
    if (!tool.is_object() || !tool.contains("function") ||
        !tool.at("function").is_object() ||
        !tool.at("function").contains("name") ||
        !tool.at("function").at("name").is_string() ||
        tool.at("function").at("name").get<std::string>().empty() ||
        (tool.at("function").contains("description") &&
         !tool.at("function").at("description").is_string()) ||
        tool.at("function").at("name").get<std::string>() == kSearchTool) {
      return;
    }
  }
  json catalog = json::array();
  json names = json::array();
  for (const auto& tool : original_.at("tools")) {
    const auto& function = tool.at("function");
    names.push_back(function.at("name"));
    catalog.push_back({{"name", function.value("name", std::string{})},
                       {"description", function.value("description", std::string{}).substr(0, 160)}});
  }
  if (!initial_.contains("messages") || !initial_.at("messages").is_array()) return;
  initial_["tools"] = json::array({BridgeDefinition(names)});
  initial_["stream"] = false;
  initial_.erase("stream_options");
  initial_["messages"].insert(initial_["messages"].begin(),
      json{{"role", "system"},
           {"content", "Available tools (names and short descriptions): " + catalog.dump() +
                       "\nIf a tool is needed, call naim_tool_search with the exact tool names. "
                       "Do not give tool arguments before the schema is loaded. "
                       "If no tool is needed, answer normally."}});
  active_ = true;
}

bool ToolDisclosureService::active() const { return active_; }
const json& ToolDisclosureService::initial_request() const { return initial_; }
const json& ToolDisclosureService::original_request() const { return original_; }

bool ToolDisclosureService::IsInternalCall(const json& response) const {
  const json* message = FirstMessage(response);
  if (message == nullptr || !message->contains("tool_calls") ||
      !message->at("tool_calls").is_array()) return false;
  for (const auto& call : message->at("tool_calls")) {
    if (call.is_object() && call.contains("function") &&
        call.at("function").is_object() &&
        call.at("function").contains("name") &&
        call.at("function").at("name").is_string() &&
        call.at("function").at("name").get<std::string>() == kSearchTool) return true;
  }
  return false;
}

std::optional<json> ToolDisclosureService::ContinueAfter(const json& response) const {
  if (!active_ || !IsInternalCall(response)) return std::nullopt;
  const json* message = FirstMessage(response);
  const auto& calls = message->at("tool_calls");
  if (calls.size() != 1 || !calls.at(0).is_object() ||
      !calls.at(0).contains("function") || !calls.at(0).at("function").is_object() ||
      !calls.at(0).at("function").contains("name") ||
      !calls.at(0).at("function").at("name").is_string() ||
      calls.at(0).at("function").at("name").get<std::string>() != kSearchTool) {
    return std::optional<json>(original_);  // An ambiguous internal call must not reach the client.
  }
  const auto& call = calls.at(0);
  if (!call.contains("id") || !call.at("id").is_string() ||
      call.at("id").get<std::string>().empty()) return std::optional<json>(original_);
  const auto& function = call.at("function");
  if (!function.contains("arguments") || !function.at("arguments").is_string()) {
    return std::optional<json>(original_);
  }
  const auto arguments = json::parse(function.at("arguments").get<std::string>(), nullptr, false);
  if (!arguments.is_object() || !arguments.contains("tool_names") ||
      !arguments.at("tool_names").is_array() || arguments.at("tool_names").empty() ||
      arguments.at("tool_names").size() > 8) return std::optional<json>(original_);

  const auto& all = original_.at("tools");
  json next = original_;
  next["tools"] = json::array();
  json names = json::array();
  std::unordered_set<std::string> seen;
  for (const auto& selected : arguments.at("tool_names")) {
    if (!selected.is_string()) return std::optional<json>(original_);
    const auto name = selected.get<std::string>();
    if (!seen.insert(name).second) continue;
    bool found = false;
    for (const auto& tool : all) {
      if (tool.at("function").at("name") == name) {
        next["tools"].push_back(tool);
        names.push_back(name);
        found = true;
        break;
      }
    }
    if (!found) return std::optional<json>(original_);
  }
  next["stream"] = false;
  next["messages"].push_back(*message);
  next["messages"].push_back(json{{"role", "tool"},
      {"tool_call_id", call.value("id", std::string{})},
      {"content", json{{"available", names}, {"status", "schemas_loaded"}}.dump()}});
  return std::optional<json>(std::move(next));
}

}  // namespace naim::interaction_runtime
