#include "naim/api/mcp/mcp_operations.h"
#include "naim/api/mcp/mcp_operation_fields.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/auth/service_account_scopes.h"
#include "naim/operations/operation_input_schema.h"
#include <algorithm>
#include <cctype>
#include <nlohmann/json-schema.hpp>
#include <stdexcept>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
bool Sensitive(std::string name) {
  std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  const bool public_token_field =
      name == "tokenizer" || name == "tokenizer_path" || name == "max_tokens" ||
      name == "max_new_tokens" || name == "input_tokens" ||
      name == "output_tokens" || name == "total_tokens" ||
      name == "prompt_tokens" || name == "completion_tokens" ||
      name == "tokens_per_second" || name == "token_count" ||
      name == "num_tokens" || name == "ctc_beam_tokens" ||
      // Plane desired state limits, not credentials.
      name == "max_prompt_tokens" || name == "token_budget" ||
      name == "max_num_batched_tokens" ||
      name == "max_total_completion_tokens" ||
      name == "num_speculative_tokens" ||
      name == "knowledge_context_token_budget" ||
      name == "thinking_token_budget";
  return (!public_token_field && name.find("token") != std::string::npos) ||
         name.find("secret") != std::string::npos ||
         name.find("password") != std::string::npos ||
         name.find("private_key") != std::string::npos ||
         name.find("credential") != std::string::npos ||
         name == "environment" || name == "env" || name == "env_file" ||
         name == "headers" || name == "authorization";
}
Json Redact(const Json &value, int depth = 0) {
  if (depth > 32)
    return {{"omitted", "Depth limit. Read a specific object."}};
  if (value.is_object()) {
    Json result = Json::object();
    for (const auto &[name, item] : value.items()) {
      if (Sensitive(name))
        continue;
      if (name.ends_with("_json") && item.is_string()) {
        const auto parsed =
            Json::parse(item.get<std::string>(), nullptr, false);
        if (!parsed.is_discarded())
          result[name] = Redact(parsed, depth + 1);
        continue;
      }
      result[name] = Redact(item, depth + 1);
    }
    return result;
  }
  if (value.is_array()) {
    Json result = Json::array();
    for (const auto &item : value)
      result.push_back(Redact(item, depth + 1));
    return result;
  }
  return value;
}
} // namespace
Json McpOperationDescription(const operations::Operation &operation) {
  return {{"id", operation.name},
          {"module", operation.module},
          {"manage", operation.apply},
          {"description", operation.description},
          {"input_schema", operations::OperationInputSchema::ForMcp(operation)}};
}
bool McpOperationAllowed(const Json &key,
                         const operations::Operation &operation) {
  if (!operation.mcp_exclusion.empty())
    return false;
  const bool manage = operation.apply;
  const std::string &module = operation.module;
  if (!McpKeys::Allows(key, module, manage))
    return false;
  const std::string role = key.value("owner_role", std::string{});
  if (manage && !OwnerRoleAllowsMcpManage(role, module))
    return false;
  if ((operation.name.starts_with("training.cleanup.") ||
       operation.name == "training.storage.plan" ||
       operation.name == "training.storage.execute" ||
       operation.name == "training.jobs.delete") &&
      key.value("model_delete", std::string("none")) == "none")
    return false;
  // The deletion of a job can remove the files that it made.
  if ((operation.name == "models.delete" ||
       operation.name == "models.jobs.delete") &&
      key.value("model_delete", std::string("none")) != "all")
    return false;
  return true;
}
HttpRequest McpOperationRequest(const operations::Operation &operation,
                                const Json &arguments) {
  McpOperationFields::Check(operation, arguments);
  nlohmann::json_schema::json_validator validator;
  validator.set_root_schema(operations::OperationInputSchema::ForMcp(operation));
  validator.validate(arguments);
  HttpRequest request;
  request.method = operation.method;
  request.path = operation.path;
  for (const auto &name :
       operations::OperationInputSchema::PathArguments(operation.path)) {
    const auto token = "{" + name + "}";
    request.path.replace(request.path.find(token), token.size(),
                         arguments.at(name).get<std::string>());
  }
  if (arguments.contains("body"))
    request.body = arguments.at("body").dump();
  const auto query = arguments.value("query", Json::object());
  for (const auto &[key, value] : query.items()) {
    if (Sensitive(key))
      throw std::invalid_argument(
          "Credentials are not MCP operation parameters.");
    request.query_params[key] = value.get<std::string>();
  }
  request.headers["content-type"] = "application/json";
  return request;
}
Json McpCompactResult(const Json &value, const Json &options) {
  Json result = Redact(value);
  const auto query = options.value("query", std::string{});
  if (!query.empty()) {
    auto lower = [](std::string text) {
      std::transform(
          text.begin(), text.end(), text.begin(),
          [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      return text;
    };
    const auto needle = lower(query);
    const auto filter = [&](Json &array) {
      array.erase(
          std::remove_if(
              array.begin(), array.end(),
              [&](const Json &item) {
                if (!item.is_object())
                  return true;
                for (const auto *field : {"id", "name", "label", "type",
                                          "format", "kind", "description",
                                          "usage_summary"})
                  if (item.contains(field) && item.at(field).is_string() &&
                      lower(item.at(field).get<std::string>()).find(needle) !=
                          std::string::npos)
                    return false;
                return true;
              }),
          array.end());
    };
    if (result.is_array())
      filter(result);
    else if (result.is_object())
      for (auto &[name, item] : result.items())
        if (item.is_array())
          filter(item);
  }

  if (options.contains("select")) {
    Json selected = Json::object();
    const auto fields = options.at("select");
    if (!fields.is_array() || fields.size() > 20)
      throw std::invalid_argument("Select up to 20 JSON pointer fields.");
    for (const auto &field : fields) {
      const auto path = field.get<std::string>();
      const Json::json_pointer pointer(path);
      if (result.contains(pointer))
        selected[path] = result.at(pointer);
    }
    result = std::move(selected);
  }
  const int limit = std::clamp(options.value("limit", 20), 1, 100);
  const int offset = options.value("offset", 0);
  if (offset < 0)
    throw std::invalid_argument("Use a nonnegative offset.");
  Json pages = Json::array();
  const auto page = [&](Json &array, const std::string &path) {
    const auto count = static_cast<int>(array.size());
    Json items = Json::array();
    for (int i = offset; i < count && i < offset + limit; ++i)
      items.push_back(array[i]);
    array = std::move(items);
    pages.push_back(
        {{"path", path},
         {"total", count},
         {"next_offset",
          offset + limit < count ? Json(offset + limit) : Json(nullptr)}});
  };
  if (result.is_array())
    page(result, "");
  else if (result.is_object()) {
    for (auto &[key, item] : result.items())
      if (item.is_array())
        page(item, (Json::json_pointer{} / key).to_string());
  }
  return {{"data", result}, {"pages", pages}};
}
} // namespace naim::controller
