#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <string>

namespace naim::controller {

// The tools of the MCP server. They find, describe and run the operations of
// the registry, so a new operation needs no new tool.
class McpTools final {
 public:
  // The tools as tools/list gives them.
  static const nlohmann::json& List();
  static bool Has(const std::string& name);
  // Why the arguments do not agree with the schema of the tool. nullopt: they
  // agree.
  static std::optional<std::string> ArgumentError(const std::string& name,
                                                  const nlohmann::json& arguments);

 private:
  static nlohmann::json Build();
  static nlohmann::json Tool(const std::string& name, const std::string& description,
                             nlohmann::json properties, const nlohmann::json& required,
                             bool changes);
};

}  // namespace naim::controller
