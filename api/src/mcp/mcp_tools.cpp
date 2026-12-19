#include "naim/api/mcp/mcp_tools.h"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <nlohmann/json-schema.hpp>
#include <utility>

#include "naim/knowledge/context_budget.h"

namespace naim::controller {

using Json = nlohmann::json;

const Json& McpTools::List() {
  static const Json tools = Build();
  return tools;
}

bool McpTools::Has(const std::string& name) {
  return std::ranges::any_of(List(), [&](const Json& tool) { return tool.at("name") == name; });
}

std::optional<std::string> McpTools::ArgumentError(const std::string& name,
                                                   const Json& arguments) {
  constexpr std::size_t kMaxReason = 500;
  const auto tool = std::ranges::find_if(
      List(), [&](const Json& candidate) { return candidate.at("name") == name; });
  nlohmann::json_schema::json_validator validator;
  validator.set_root_schema(tool->at("inputSchema"));
  try {
    validator.validate(arguments);
    return std::nullopt;
  } catch (const std::exception& error) {
    // The reason can have the complete value of the caller.
    return knowledge::ContextUtf8Prefix(error.what(), kMaxReason);
  }
}

Json McpTools::Build() {
  const auto text = [](const int max) { return Json{{"type", "string"}, {"maxLength", max}}; };
  const auto name = [](const int max) {
    return Json{{"type", "string"}, {"minLength", 1}, {"maxLength", max}};
  };
  // The largest integer that each JSON reader keeps exactly.
  constexpr std::int64_t kMaxOffset = 9007199254740991;
  const Json options{
      {"type", "object"},
      {"properties",
       {{"select", {{"type", "array"}, {"maxItems", 20}, {"items", text(200)}}},
        {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 100}}},
        {"offset", {{"type", "integer"}, {"minimum", 0}, {"maximum", kMaxOffset}}},
        {"detail", {{"type", "boolean"}}},
        {"type", text(100)},
        {"query", text(200)}}},
      {"additionalProperties", false}};
  const Json arguments{{"type", "object"}, {"additionalProperties", Json::object()}};
  return Json::array(
      {Tool("naim_discover",
            "Find permitted NAIM operations. Filter by module or query; schemas are loaded only "
            "with naim_describe.",
            {{"module", text(40)}, {"query", text(200)}, {"options", options}}, Json::array(),
            false),
       Tool("naim_describe",
            "Read the input schema of one permitted NAIM operation before calling it.",
            {{"operation", name(100)}, {"options", options}}, Json::array({"operation"}), false),
       Tool("naim_read",
            "Read NAIM data with a discovered operation. Use select JSON pointers, pages and "
            "cursors. Full run graphs require detail=true.",
            {{"operation", name(100)}, {"arguments", arguments}, {"options", options}},
            Json::array({"operation"}), false),
       Tool("naim_apply",
            "Perform a permitted NAIM change. Use a unique stable request_id per intended change; "
            "retain it across retries. GPU work obeys the key and run budgets.",
            {{"operation", name(100)},
             {"arguments", arguments},
             {"request_id", name(128)},
             {"options", options}},
            Json::array({"operation", "request_id"}), true)});
}

Json McpTools::Tool(const std::string& name, const std::string& description, Json properties,
                    const Json& required, const bool changes) {
  Json schema{{"$schema", "https://json-schema.org/draft/2020-12/schema"},
              {"type", "object"},
              {"properties", std::move(properties)},
              {"additionalProperties", false}};
  if (!required.empty()) {
    schema["required"] = required;
  }
  return {{"name", name},
          {"description", description},
          {"inputSchema", std::move(schema)},
          {"annotations",
           {{"readOnlyHint", !changes},
            {"destructiveHint", changes},
            {"openWorldHint", false}}}};
}

}  // namespace naim::controller
