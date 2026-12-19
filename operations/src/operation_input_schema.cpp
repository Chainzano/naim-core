#include "naim/operations/operation_input_schema.h"

namespace naim::operations {

nlohmann::json OperationInputSchema::Of(const Operation& operation) {
  nlohmann::json properties = nlohmann::json::object();
  nlohmann::json required = nlohmann::json::array();
  for (const auto& argument : PathArguments(operation.path)) {
    properties[argument] = {{"type", "string"},
                            {"minLength", 1},
                            {"maxLength", 200},
                            {"pattern", "^[A-Za-z0-9_.:-]+$"}};
    required.push_back(argument);
  }
  if (!operation.id_help.empty()) {
    properties["id"]["description"] = operation.id_help;
  }
  if (operation.body) {
    properties["body"] = Body(operation);
    if (operation.body_required) {
      required.push_back("body");
    }
  }
  properties["query"] = {
      {"type", "object"},
      {"maxProperties", 20},
      {"additionalProperties", {{"type", "string"}, {"maxLength", 500}}}};
  return {{"type", "object"},
          {"properties", std::move(properties)},
          {"required", std::move(required)},
          {"additionalProperties", false}};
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

nlohmann::json OperationInputSchema::Field(const OperationField& field) {
  nlohmann::json schema{{"type", field.type}};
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
