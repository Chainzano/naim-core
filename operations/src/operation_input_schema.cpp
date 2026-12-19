#include "naim/operations/operation_input_schema.h"

namespace naim::operations {

nlohmann::json OperationInputSchema::Of(const Operation& operation) {
  nlohmann::json properties = nlohmann::json::object();
  nlohmann::json required = nlohmann::json::array();
  for (auto argument : PathArguments(operation.path)) {
    if (argument.ends_with('*')) {
      // The rest of the path has more than one part, or it is empty.
      argument.pop_back();
      properties[argument] = {{"type", "string"}, {"maxLength", 2000}};
      required.push_back(argument);
      continue;
    }
    properties[argument] = {{"type", "string"},
                            {"minLength", 1},
                            {"maxLength", 200},
                            {"pattern", "^[A-Za-z0-9_.:-]+$"}};
    required.push_back(argument);
  }
  if (!operation.id_help.empty()) {
    properties["id"]["description"] = operation.id_help;
  }
  if (operation.method == "*") {
    properties["method"] = {{"type", "string"},
                            {"enum", {"GET", "POST", "PUT", "PATCH", "DELETE"}}};
    required.push_back("method");
  }
  if (operation.body) {
    properties["body"] = Body(operation);
    if (operation.body_required) {
      required.push_back("body");
    }
  }
  properties["query"] = Query(operation);
  return {{"type", "object"},
          {"properties", std::move(properties)},
          {"required", std::move(required)},
          {"additionalProperties", false}};
}

nlohmann::json OperationInputSchema::ForMcp(const Operation& operation) {
  auto offered = operation;
  const auto hidden = [](const OperationField& field) { return !field.mcp; };
  std::erase_if(offered.fields, hidden);
  std::erase_if(offered.query, hidden);
  auto schema = Of(offered);
  for (const char* part : {"body", "query"}) {
    if (schema["properties"].contains(part)) {
      schema["properties"][part]["additionalProperties"] = false;
    }
  }
  return schema;
}

std::vector<std::string> OperationInputSchema::PathArguments(const std::string& path) {
  std::vector<std::string> arguments;
  for (auto open = path.find('{'); open != std::string::npos; open = path.find('{', open + 1)) {
    arguments.push_back(path.substr(open + 1, path.find('}', open) - open - 1));
  }
  return arguments;
}

nlohmann::json OperationInputSchema::Body(const Operation& operation) {
  nlohmann::json fields = nlohmann::json::object();
  nlohmann::json required = nlohmann::json::array();
  if (operation.revision) {
    fields["revision"] = {{"type", "integer"}, {"minimum", *operation.revision}};
    required.push_back("revision");
  }
  for (const auto& field : operation.fields) {
    fields[field.name] = Field(field);
    if (field.required) {
      required.push_back(field.name);
    }
  }
  nlohmann::json body{{"type", "object"}, {"properties", std::move(fields)}};
  if (!required.empty()) {
    body["required"] = std::move(required);
  }
  return body;
}

nlohmann::json OperationInputSchema::Query(const Operation& operation) {
  const nlohmann::json text{{"type", "string"}, {"maxLength", 500}};
  nlohmann::json query{
      {"type", "object"}, {"maxProperties", 20}, {"additionalProperties", text}};
  for (const auto& field : operation.query) {
    query["properties"][field.name] = text;
    query["properties"][field.name]["description"] =
        (field.required ? "Necessary. " : "") + field.help;
  }
  return query;
}

nlohmann::json OperationInputSchema::Field(const OperationField& field) {
  nlohmann::json schema{{"type", field.type}};
  if (field.nullable) {
    schema["type"] = nlohmann::json::array({field.type, "null"});
  }
  if (!field.help.empty()) {
    schema["description"] = field.help;
  }
  if (!field.items.empty()) {
    schema["items"] = {{"type", field.items}};
  }
  if (!field.values.empty()) {
    schema["enum"] = field.values;
  }
  if (!field.properties.empty()) {
    for (const auto& property : field.properties) {
      schema["properties"][property.name] = Field(property);
    }
    schema["additionalProperties"] = false;
  }
  return schema;
}

}  // namespace naim::operations
