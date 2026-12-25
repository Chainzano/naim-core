#include "naim/control/training/training_executor_contract.h"
#include "naim/control/training/training_placement.h"
#include "naim/control/training/training_artifacts.h"
#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <nlohmann/json-schema.hpp>
#include <optional>
#include <set>
#include <stdexcept>
#include <vector>

namespace naim::controller {
using Json = nlohmann::json;
namespace {
const Json &ExecutorSchema() {
  static const auto schema = Json::parse(
#include "training_executor_schema.inc"
  );
  return schema;
}
void LocalSchema(const Json &schema) {
  if (schema.is_object()) {
    for (auto it = schema.begin(); it != schema.end(); ++it) {
      if (it.key() == "$ref" &&
          (!it.value().is_string() ||
           !it.value().get<std::string>().starts_with("#/")))
        throw std::invalid_argument(
            "Parameter schemas must use local references.");
      LocalSchema(it.value());
    }
  } else if (schema.is_array()) {
    for (const auto &item : schema)
      LocalSchema(item);
  }
}
void ParameterFormat(const std::string &format, const std::string &value) {
  // Resource annotations are resolved against controller inventory. Standard
  // string formats retain the schema library's validation.
  if (format.starts_with("naim:"))
    return;
  nlohmann::json_schema::default_string_format_check(format, value);
}
Json Validate(const Json &schema, const Json &value) {
  nlohmann::json_schema::json_validator validator(nullptr, ParameterFormat);
  validator.set_root_schema(schema);
  try {
    return validator.validate(value);
  } catch (const std::exception &error) {
    throw std::invalid_argument(error.what());
  }
}
} // namespace

void ValidateTrainingRuntimeImage(const Json &image) {
  Validate(ExecutorSchema().at("properties").at("image"), image);
}

std::uint64_t TrainingExecutorWriteEstimate(const Json &disk,
                                            std::uint64_t input_bytes,
                                            std::uint64_t model_bytes,
                                            std::uint64_t checkpoint_bytes) {
  return disk.value("temporary_bytes", std::uint64_t{0}) +
         static_cast<std::uint64_t>(input_bytes *
                                    disk.value("input_multiplier", 0.0)) +
         static_cast<std::uint64_t>(
             model_bytes * (disk.value("model_multiplier", 0.0) +
                            4.0 * disk.value("checkpoint_copies", 0))) +
         static_cast<std::uint64_t>(checkpoint_bytes *
                                    disk.value("checkpoint_multiplier", 0.0));
}

Json ValidateTrainingExecutor(const Json &manifest) {
  Validate(ExecutorSchema(), manifest);
  std::set<std::string> operations;
  for (const auto &operation : manifest.at("operations")) {
    if (!operations.insert(operation.at("id")).second)
      throw std::invalid_argument("Executor operation IDs must be distinct.");
    for (const auto *kind : {"inputs", "outputs"}) {
      std::set<std::string> ports;
      for (const auto &port : operation.at(kind))
        if (!ports.insert(port.at("key")).second || port.at("key") == "after" ||
            (std::string(kind) == "outputs" && port.value("multiple", false)))
          throw std::invalid_argument(
              "Operation ports must be distinct, must not use after and must "
              "produce one descriptor per output.");
    }
    LocalSchema(operation.at("parameters"));
    nlohmann::json_schema::json_validator validator(nullptr, ParameterFormat);
    validator.set_root_schema(operation.at("parameters"));
    const auto &properties = operation.at("parameters").at("properties");
    if (operation.contains("native_source_parameter")) {
      const auto key =
          operation.at("native_source_parameter").get<std::string>();
      if (operation.at("resources").at("gpu") != false ||
          !properties.contains(key) ||
          properties.at(key).value("type", std::string{}) != "string")
        throw std::invalid_argument(
            "Native source adoption needs a declared source selector and a "
            "file-only operation.");
    }
    for (auto it = properties.begin(); it != properties.end(); ++it)
      if (!it.value().contains("title") || !it.value().contains("description"))
        throw std::invalid_argument(
            "Every parameter needs a title and an explanation.");
  }
  std::set<std::string> plans;
  for (const auto &plan : manifest.value("plans", Json::array())) {
    if (!plans.insert(plan.at("id")).second)
      throw std::invalid_argument("Plan IDs must be distinct.");
    LocalSchema(plan.at("parameters"));
    nlohmann::json_schema::json_validator validator(nullptr, ParameterFormat);
    validator.set_root_schema(plan.at("parameters"));
    const auto properties = plan.at("parameters").at("properties");
    for (auto field = properties.begin(); field != properties.end(); ++field)
      if (!field.value().contains("title") ||
          !field.value().contains("description"))
        throw std::invalid_argument(
            "Every plan field needs a title and an explanation.");
  }
  return manifest;
}

namespace {
void PlanInputs(const Json &value, std::set<std::string> &inputs) {
  if (value.is_object() && value.value("$input", Json(nullptr)).is_string())
    inputs.insert(value.at("$input"));
  if (value.is_structured())
    for (const auto &item : value)
      PlanInputs(item, inputs);
}
void RemoveActionTimers(Json &value, std::set<std::string> &removed) {
  if (value.is_object() && value.contains("max_minutes")) {
    PlanInputs(value.at("max_minutes"), removed);
    value.erase("max_minutes");
  }
  // Only graph settings own this timer. Executor parameters can use the same
  // field name for a different purpose and must remain unchanged.
  if (value.is_object() && value.contains("$merge"))
    for (auto &item : value["$merge"])
      RemoveActionTimers(item, removed);
}
Json CompletionPlan(Json plan, const Json &executor, const Json &executors) {
  std::set<std::string> removed, retained;
  for (auto &node : plan.at("graph").at("nodes")) {
    if (!node.value("type", Json(nullptr)).is_string())
      continue;
    auto type = node.at("type").get<std::string>();
    if (type.starts_with("runtime.self."))
      type = "runtime." + executor.at("id").get<std::string>() + "." +
             type.substr(13);
    bool training = type == "train";
    if (type.starts_with("runtime.")) {
      try {
        training = TrainingExecutorOperation(executors, type)
                       .at("operation")
                       .value("category", std::string{}) == "train";
      } catch (const std::invalid_argument &) {
        continue; // Keep unavailable plans visible with their missing
                  // operations.
      }
    }
    if (!training && node.contains("settings")) {
      RemoveActionTimers(node["settings"], removed);
      if (type == "release_workspaces" && node["settings"].contains("options"))
        RemoveActionTimers(node["settings"]["options"], removed);
    }
  }
  PlanInputs(plan.at("graph"), retained);
  auto &schema = plan["parameters"];
  for (const auto &key : removed)
    if (!retained.contains(key)) {
      schema["properties"].erase(key);
      for (const auto *list : {"required", "x-naim-order"})
        if (schema.contains(list)) {
          auto &items = schema[list];
          items.erase(std::remove(items.begin(), items.end(), Json(key)),
                      items.end());
        }
    }
  return plan;
}
} // namespace

Json TrainingPlans(const Json &executors) {
  Json result = Json::array();
  for (const auto &executor : executors)
    for (auto plan : executor.value("plans", Json::array())) {
      plan = CompletionPlan(std::move(plan), executor, executors);
      plan["id"] = executor.at("id").get<std::string>() + "." +
                   plan.at("id").get<std::string>();
      plan["executor_version"] = executor.at("version");
      plan["executor_label"] = executor.at("label");
      Json missing = Json::array();
      for (const auto &node : plan.at("graph").at("nodes")) {
        if (!node.value("type", Json(nullptr)).is_string())
          continue;
        auto type = node.at("type").get<std::string>();
        if (type.starts_with("runtime.self."))
          type = "runtime." + executor.at("id").get<std::string>() + "." +
                 type.substr(13);
        if (type.starts_with("runtime.")) {
          try {
            TrainingExecutorOperation(executors, type);
          } catch (const std::exception &) {
            missing.push_back(type);
          }
        }
      }
      plan["available"] = missing.empty();
      plan["missing_operations"] = std::move(missing);
      plan.erase("graph");
      result.push_back(std::move(plan));
    }
  return result;
}

namespace {
void ArrangePlan(Json &graph) {
  std::map<std::string, int> degree, depth;
  std::map<int, int> rows;
  std::map<std::string, std::vector<std::string>> children;
  for (const auto &node : graph.at("nodes"))
    degree[node.at("id").get<std::string>()] = 0;
  for (const auto &edge : graph.at("edges")) {
    ++degree[edge.at("target").get<std::string>()];
    children[edge.at("source").get<std::string>()].push_back(
        edge.at("target").get<std::string>());
  }
  std::vector<std::string> ready;
  for (const auto &[id, count] : degree)
    if (!count)
      ready.push_back(id);
  while (!ready.empty()) {
    const auto id = ready.back();
    ready.pop_back();
    for (const auto &child : children[id]) {
      depth[child] = std::max(depth[child], depth[id] + 1);
      if (--degree[child] == 0)
        ready.push_back(child);
    }
  }
  for (auto &node : graph.at("nodes")) {
    const auto column = depth[node.at("id").get<std::string>()];
    node["position"] = {{"x", column * 330}, {"y", rows[column] * 400}};
    ++rows[column];
  }
}

Json ProjectFields(Json resolved, const Json &rule) {
  if (rule.contains("pointer"))
    resolved =
        resolved.at(Json::json_pointer(rule.at("pointer").get<std::string>()));
  if ((rule.contains("pick") || rule.contains("exclude")) &&
      !resolved.is_object())
    throw std::invalid_argument(
        "Select named fields from an object parameter or resource.");
  if (rule.contains("pick")) {
    Json selected = Json::object();
    for (const auto &field : rule.at("pick")) {
      const auto key = field.get<std::string>();
      if (resolved.contains(key))
        selected[key] = resolved.at(key);
    }
    resolved = std::move(selected);
  }
  for (const auto &key : rule.value("exclude", Json::array()))
    resolved.erase(key.get<std::string>());
  return resolved;
}

Json BindPlan(Json value, const Json &parameters, const std::string &executor,
              const Json &resources, unsigned depth = 0) {
  if (depth > 64)
    throw std::invalid_argument("Plan nesting is too deep.");
  if (value.is_object() && value.contains("$input")) {
    for (auto item = value.begin(); item != value.end(); ++item)
      if (item.key() != "$input" && item.key() != "pointer" &&
          item.key() != "pick" && item.key() != "exclude")
        throw std::invalid_argument(
            "An input binding has an unsupported field.");
    const auto key = value.at("$input").get<std::string>();
    if (!parameters.contains(key))
      throw std::invalid_argument("Complete the plan field: " + key);
    return ProjectFields(parameters.at(key), value);
  }
  if (value.is_object() && value.size() == 1 && value.contains("$context"))
    return resources.at(
        Json::json_pointer(value.at("$context").get<std::string>()));
  if (value.is_object() && value.size() == 1 && value.contains("$resource")) {
    const auto &reference = value.at("$resource");
    const auto id = parameters.at(reference.at("input"));
    const auto &items = resources.at(reference.at("collection"));
    const auto found =
        std::find_if(items.begin(), items.end(), [&](const Json &item) {
          return item.value("id", Json(nullptr)) == id;
        });
    if (found == items.end())
      throw std::invalid_argument(
          "Select an available registered resource for " +
          reference.at("input").get<std::string>() + ".");
    return ProjectFields(*found, reference);
  }
  if (value.is_object() && value.size() == 1 && value.contains("$merge")) {
    Json merged = Json::object();
    for (const auto &part : value.at("$merge")) {
      const auto bound =
          BindPlan(part, parameters, executor, resources, depth + 1);
      if (!bound.is_object())
        throw std::invalid_argument("Plan merge parts must be named fields.");
      merged.update(bound);
    }
    return merged;
  }
  if (value.is_object() || value.is_array())
    for (auto &item : value)
      item = BindPlan(item, parameters, executor, resources, depth + 1);
  if (value.is_object() && value.contains("type") &&
      value.at("type").is_string()) {
    const auto type = value.at("type").get<std::string>();
    if (type.starts_with("runtime.self."))
      value["type"] = "runtime." + executor + "." + type.substr(13);
  }
  return value;
}
} // namespace

Json GenerateTrainingPlan(const Json &executors, const std::string &id,
                          const Json &parameters, const Json &resources) {
  for (const auto &executor : executors)
    for (auto plan : executor.value("plans", Json::array()))
      if (id == executor.at("id").get<std::string>() + "." +
                    plan.at("id").get<std::string>()) {
        plan = CompletionPlan(std::move(plan), executor, executors);
        const auto values = TrainingExecutorParameters(plan, parameters);
        const auto properties = plan.at("parameters").at("properties");
        for (auto field = properties.begin(); field != properties.end();
             ++field) {
          if (!field.value().contains("x-naim-resource") ||
              !values.contains(field.key()))
            continue;
          const auto &rule = field.value().at("x-naim-resource");
          if (rule.value("allow_empty", false) && values.at(field.key()) == "")
            continue;
          const auto &items = resources.at(rule.at("collection"));
          const auto found =
              std::find_if(items.begin(), items.end(), [&](const Json &item) {
                return item.value("id", Json(nullptr)) ==
                       values.at(field.key());
              });
          bool valid = found != items.end();
          if (valid) {
            for (const auto &key : rule.value("required_fields", Json::array()))
              valid &= found->contains(key.get<std::string>());
            const auto match = rule.value("match", Json::object());
            for (auto item = match.begin(); item != match.end(); ++item) {
              const auto actual = found->value(item.key(), Json(nullptr));
              valid &= item.value().is_array()
                           ? std::find(item.value().begin(), item.value().end(),
                                       actual) != item.value().end()
                           : actual == item.value();
            }
            const auto match_parameters =
                rule.value("match_parameter", Json::object());
            for (auto item = match_parameters.begin();
                 item != match_parameters.end(); ++item)
              valid &= found->value(item.key(), Json(nullptr)) ==
                       values.at(item.value().get<std::string>());
            const auto match_resources =
                rule.value("match_resource", Json::object());
            for (auto item = match_resources.begin();
                 item != match_resources.end(); ++item) {
              const auto &condition = item.value();
              const auto &sources = resources.at(condition.at("collection"));
              const auto source = std::find_if(
                  sources.begin(), sources.end(), [&](const Json &source) {
                    return source.value("id", Json(nullptr)) ==
                           values.at(condition.at("input"));
                  });
              valid &= source != sources.end() &&
                       found->value(item.key(), Json(nullptr)) ==
                           source->at(Json::json_pointer(
                               condition.at("pointer").get<std::string>()));
            }
          }
          if (!valid)
            throw std::invalid_argument(
                "Choose an available " +
                field.value().at("title").get<std::string>() +
                " that matches the selected node and dataset.");
        }
        auto graph =
            BindPlan(plan.at("graph"), values, executor.at("id"), resources);
        if (graph.value("auto_layout", false))
          ArrangePlan(graph);
        return {{"graph", std::move(graph)},
                {"generated_from",
                 {{"plan_id", id},
                  {"executor_version", executor.at("version")},
                  {"executor_image", executor.at("image")},
                  {"parameters", values}}}};
      }
  throw std::invalid_argument("Select a registered training plan.");
}

Json TrainingExecutors(ControllerStore &store) {
  const auto saved = store.LoadControllerSetting("training.executors.v1");
  if (!saved)
    return Json::array();
  auto executors = Json::parse(*saved);
  if (!executors.is_array() || executors.size() > 100)
    throw std::invalid_argument("The executor registry is not a bounded list.");
  std::set<std::string> ids;
  for (const auto &executor : executors) {
    ValidateTrainingExecutor(executor);
    if (!ids.insert(executor.at("id")).second)
      throw std::invalid_argument("Executor IDs must be distinct.");
  }
  return executors;
}

Json TrainingExecutorParameters(const Json &operation, const Json &parameters) {
  auto values = parameters;
  if (!values.is_object())
    throw std::invalid_argument("Operation parameters must be an object.");
  for (auto it = operation.at("parameters").at("properties").begin();
       it != operation.at("parameters").at("properties").end(); ++it)
    if (!values.contains(it.key()) && it.value().contains("default"))
      values[it.key()] = it.value().at("default");
  Validate(operation.at("parameters"), values);
  return values;
}

Json TrainingExecutorOperation(const Json &executors, const std::string &type) {
  for (const auto &executor : executors)
    for (const auto &operation : executor.at("operations"))
      if (type == "runtime." + executor.at("id").get<std::string>() + "." +
                      operation.at("id").get<std::string>())
        return {{"executor", executor}, {"operation", operation}};
  throw std::invalid_argument("Select a registered executor operation.");
}

Json TrainingExecutorMounts(const Json &operation, const Json &parameters,
                            const std::string &storage_root) {
  Json mounts = Json::array();
  const auto root = std::filesystem::path(storage_root).lexically_normal();
  for (const auto &mount : operation.value("mounts", Json::array())) {
    bool matches = true;
    const auto conditions = mount.value("when", Json::object());
    for (auto it = conditions.begin(); it != conditions.end(); ++it)
      matches &= parameters.contains(it.key()) &&
                 parameters.at(it.key()) == it.value();
    if (!matches)
      continue;
    const auto path =
        std::filesystem::path(
            parameters.at(mount.at("parameter")).get<std::string>())
            .lexically_normal();
    const auto relative = path.lexically_relative(root);
    if (!root.is_absolute() || root == root.root_path() ||
        !path.is_absolute() || path == path.root_path() || relative.empty() ||
        std::any_of(relative.begin(), relative.end(),
                    [](const auto &part) { return part == ".."; }))
      throw std::invalid_argument(
          "Select a source inside the node's registered storage directory.");
    mounts.push_back(path.string());
  }
  return mounts;
}

void PrepareTrainingExecutorInputs(ControllerStore &store,
                                   const std::string &node,
                                   const std::string &root, Json &inputs,
                                   Json &configuration, bool gpu,
                                   TrainingArtifacts *versions) {
  configuration["executor_archives"] = Json::array();
  configuration["executor_files"] = Json::array();
  std::unique_ptr<TrainingArtifacts> owned;
  if (!versions) {
    owned = std::make_unique<TrainingArtifacts>(store);
    versions = owned.get();
  }
  const auto destination_host = store.LoadRegisteredHost(node);
  const bool input_cache =
      destination_host && Json::parse(destination_host->capabilities_json)
                                  .value("runtime_capabilities", Json::object())
                                  .value("training_input_cache", 0) >= 1;
  std::set<std::string> archives;
  std::set<std::string> file_versions;
  std::function<void(Json &)> prepare = [&](Json &input) {
    // The copy role belongs to the controller inventory, not the SDK manifest.
    input.erase("copy_role");
    for (auto &dependency : input["dependency_bindings"])
      prepare(dependency);
    if (!input.is_object() || !input.contains("path") ||
        !input.contains("node_name"))
      return;
    // Resolve() selects a ready checked local replica. CommitJob pins its
    // paths under the same transaction as workspace retirement. A pass-through
    // operation needs an owned cache view before Docker; separate bind mounts
    // cannot create a hard link even on the same host filesystem.
    if (input.at("node_name") == node &&
        !configuration.value("executor_owned_inputs", false))
      return;
    if (gpu && !input_cache)
      throw std::invalid_argument(
          "Prepare this input on the execution node before GPU work.");
    const auto &publication = input.at("storage_publication");
    if (publication.value("status", std::string{}) != "verified")
      throw std::invalid_argument(
          "The input archive must be verified on storage before transfer.");
    const auto host = store.LoadRegisteredHost(publication.at("node_name"));
    if (!host)
      throw std::invalid_argument(
          "The artifact storage node is not registered.");
    const auto capabilities = Json::parse(host->capabilities_json);
    const auto storage_root = capabilities.value("storage_root", std::string{});
    if (publication.value("type", std::string{}) == "files-v2") {
      const auto payload = std::filesystem::path(
          publication.at("payload_relative_path").get<std::string>());
      const auto manifest = std::filesystem::path(
          publication.at("manifest_relative_path").get<std::string>());
      const auto contained = [](const std::filesystem::path &path) {
        return !path.empty() && !path.is_absolute() &&
               path.lexically_normal() == path &&
               std::none_of(path.begin(), path.end(), [](const auto &part) {
                 return part == ".." || part == ".";
               });
      };
      if (!std::filesystem::path(storage_root).is_absolute() ||
          storage_root == "/" || !contained(payload) || !contained(manifest))
        throw std::invalid_argument(
            "The artifact has an invalid file storage location.");
      const auto sha = input.at("sha256").get<std::string>();
      const auto destination = root + "/inputs/" + sha;
      if (file_versions.insert(sha).second)
        configuration["executor_files"].push_back(
            {{"storage_node_name", host->node_name},
             {"payload_source_path",
              (std::filesystem::path(storage_root) / payload).string()},
             {"payload_kind", publication.at("payload_kind")},
             {"manifest_source_path",
              (std::filesystem::path(storage_root) / manifest).string()},
             {"manifest_sha256", publication.at("manifest_sha256")},
             {"sha256", sha},
             {"target_root", destination}});
      input["transfer"] = {{"type", "files-v2"}, {"target_root", destination}};
      return;
    }
    const auto relative = std::filesystem::path(
        publication.at("relative_path").get<std::string>());
    const auto artifact_relative = std::filesystem::path(
        input.at("artifact_relative_path").get<std::string>());
    const auto contained = [](const std::filesystem::path &path) {
      return !path.empty() && !path.is_absolute() &&
             std::none_of(path.begin(), path.end(),
                          [](const auto &part) { return part == ".."; });
    };
    if (!std::filesystem::path(storage_root).is_absolute() ||
        !contained(relative) || !contained(artifact_relative))
      throw std::invalid_argument(
          "The artifact has an invalid storage location.");
    const auto digest = publication.at("archive_sha256").get<std::string>();
    if (digest.size() != 64 ||
        !std::all_of(digest.begin(), digest.end(),
                     [](unsigned char c) { return std::isxdigit(c); }))
      throw std::invalid_argument("The artifact archive checksum is invalid.");
    const auto cache = root + "/artifact-cache/" + digest;
    if (archives.insert(digest).second)
      configuration["executor_archives"].push_back(
          {{"storage_node_name", host->node_name},
           {"archive_path",
            (std::filesystem::path(storage_root) / relative).string()},
           {"archive_sha256", digest},
           {"cache_root", cache}});
    input["transfer"] = {{"archive_path", cache + "/artifact.tar"},
                         {"archive_sha256", digest}};
  };
  std::size_t selections = 0;
  std::function<void(Json &, int)> select = [&](Json &input, int depth) {
    if (depth >= 32 || ++selections > 4096)
      throw std::invalid_argument("The input artifact list is too large.");
    if (input.is_array()) {
      if (input.size() > 256)
        throw std::invalid_argument(
            "An input can contain at most 256 artifacts.");
      for (auto &item : input)
        select(item, depth + 1);
      return;
    }
    if (!input.is_object() || !input.contains("path"))
      return;
    if (input.value("artifact_contract_version", Json(0)) != 2)
      throw std::invalid_argument(
          "Import this saved resource into artifact contract v2 before use.");
    auto selected =
        versions->Resolve(input.at("sha256"), node, gpu && !input_cache);
    if (selected.at("kind") != input.at("kind") ||
        selected.at("format") != input.at("format"))
      throw std::invalid_argument(
          "The selected artifact differs from its checked kind or format.");
    input = WithTrainingWorkflowOrigin(std::move(selected), input);
    prepare(input);
  };
  for (auto &input : inputs)
    select(input, 0);
}

Json TrainingControlBlocks() {
  auto blocks = Json::array(
      {{{"type", "artifact"},
        {"version", 1},
        {"label", "Saved artifact"},
        {"description", "Select a verified dataset, model, checkpoint or cache "
                        "by its saved identity."},
        {"inputs", Json::array()},
        {"output", "artifact"},
        {"fields",
         Json::array({{{"key", "artifact_id"},
                       {"type", "artifact"},
                       {"label", "Saved resource"},
                       {"default", ""},
                       {"help", "Choose a completed resource. NAIM resolves "
                                "its node and immutable storage version."}}})}},
       {{"type", "register_model"},
        {"version", 1},
        {"label", "Save checked model"},
        {"description", "Register the exact checked model in Model Library "
                        "after verified storage publication."},
        {"inputs",
         Json::array(
             {{{"key", "model"},
               {"type", "model"},
               {"required", true},
               {"description", "The final model package."}},
              {{"key", "checks"},
               {"type", "report"},
               {"required", true},
               {"description",
                "Complete acceptance results for this exact model."}}})},
        {"output", "model"},
        {"fields",
         Json::array({{{"key", "name"},
                       {"type", "string"},
                       {"label", "Model name"},
                       {"default", ""},
                       {"help", "The name shown in Model Library."}}})}}});
  blocks.push_back({
    {"type", "cleanup_artifacts"}, {"version", 1}, {"label", "Clean extra model versions"},
    {"description",
        "Retain the selected model and its dependencies. Preview or remove "
        "unused canonical model and checkpoint files from this run. Release "
        "local workspace copies separately."},
    {"inputs", Json::array({
      {{"key", "keep"}, {"type", "model"}, {"required", true}, {"description", "The checked model selected for retention."}},
      {{"key", "after"}, {"type", "artifact"}, {"required", false}, {"multiple", true}, {"description", "Wait for candidate evaluation, model saving and "
                              "workspace release."}}})},
    {"output", "report"},
    {"fields", Json::array({
      {{"key", "enabled"}, {"type", "boolean"}, {"label", "Enable cleanup"}, {"default", true}, {"help", "Disabled cleanup does not remove files."}},
      {{"key", "execute"}, {"type", "boolean"}, {"label", "Remove previewed files"}, {"default", false}, {"help", "Off produces a preview. On verifies each checked file, "
                       "stops if another consumer uses it, then removes unused "
                       "canonical files. Keep models, datasets, shared "
                       "dependencies, reports and manifests."}}
    })}
  });
  const Json release_scope = {
      {"type", "object"}, {"additionalProperties", false},
      {"properties", {{"source_run", {
          {"type", "string"}, {"title", "Finished run"}, {"default", ""},
          {"description", "Leave empty for this workflow. Select a completed, failed "
                          "or stopped run with no active actions. Release only finished "
                          "workspaces with checked storage copies. Keep unfinished attempts."},
          {"x-naim-resource", {{"collection", "completed_runs"}, {"allow_empty", true},
                               {"empty_label", "This workflow"}}}}}}}};
  blocks.push_back({
      {"type", "release_workspaces"}, {"version", 1},
      {"label", "Release completed workspace copies"},
      {"description", "Keep verified models, training states and logs on storage. "
                      "Remove completed local working copies after their consumers finish."},
      {"inputs", Json::array({{{"key", "after"}, {"type", "artifact"},
          {"required", false}, {"multiple", true},
          {"description", "Wait for the final saved result and all other actions."}}})},
      {"output", "report"},
      {"fields", Json::array({
          {{"key", "enabled"}, {"type", "boolean"},
           {"label", "Release local working copies"}, {"default", true},
           {"help", "Keep failed and stopped attempts for recovery. Retain "
                    "canonical storage files, reports and GPU receipts."}},
          {{"key", "options"}, {"type", "schema"}, {"label", "Release scope"},
           {"default", {{"source_run", ""}}}, {"schema", release_scope},
           {"help", "Release only completed Training workspaces. "
                    "File verification uses no GPU and has no time limit."}}})}});
  blocks.push_back(
      {{"type", "select_result"},
       {"version", 1},
       {"label", "Use selected saved result"},
       {"description", "Resolve the exact completed graph result selected by a "
                       "bounded development study."},
       {"inputs", Json::array({{{"key", "selection"},
                                {"type", "report"},
                                {"required", true},
                                {"description",
                                 "The completed eligible trial selection."}}})},
       {"output", "artifact"},
       {"fields", Json::array()}});
  return blocks;
}

Json TrainingArtifactResources(ControllerStore &store) {
  // Earlier archive outputs belong in package import, not in file-version
  // selectors. Runtime input preparation requires a registered version.
  return TrainingArtifacts(store).List();
}

Json TrainingArtifactOutput(ControllerStore &store, const Json &stage,
                            const std::string &key) {
  auto output = stage.at("result").at("outputs").at(key);
  if (!output.contains("manifest_sha256") || !output.contains("source_job_id"))
    return output;
  // Job ownership must not replace provenance in the checked file manifest.
  const auto producer = store.LoadModelTrainingJob(
      stage.at("job_ids").back().get<std::string>());
  if (!producer)
    throw std::invalid_argument("The saved artifact producer is unavailable.");
  std::optional<HostAssignment> latest;
  for (const auto &assignment : store.LoadHostAssignments(
           producer->node_name, std::nullopt, "training:" + producer->id))
    if (assignment.assignment_type == "model-training-run" &&
        (!latest || assignment.id > latest->id))
      latest = assignment;
  if (!latest)
    throw std::invalid_argument("The saved artifact report is unavailable.");
  const auto report = Json::parse(latest->progress_json);
  const auto &original = report.at("report").at("outputs").at(key);
  if (original.at("sha256") != output.at("sha256") ||
      original.at("manifest_sha256") != output.at("manifest_sha256"))
    throw std::invalid_argument(
        "The saved artifact differs from its producer report.");
  if (original.contains("source_job_id"))
    output["source_job_id"] = original.at("source_job_id");
  else
    output.erase("source_job_id");
  return output;
}

Json TrainingArtifact(ControllerStore &store, const std::string &id) {
  if (id.size() == 73 && id.starts_with("artifact-") && id.find(':') == std::string::npos)
    return TrainingArtifacts(store).Resolve(id.substr(9), "", false);
  const auto separator = id.find(':');
  const auto record = store.LoadModelTrainingRun(id.substr(0, separator));
  if (record) {
    const auto run = Json::parse(record->payload_json);
    if (!run.value("hidden", false))
      for (const auto &stage : run.value("stages", Json::array())) {
        if (stage.value("manual_status", std::string{}) != "completed")
          continue;
        const auto outputs = stage.value("result", Json::object())
                                 .value("outputs", Json::object());
        for (auto it = outputs.begin(); it != outputs.end(); ++it)
          if (id == run.at("id").get<std::string>() + ":" +
                        stage.at("key").get<std::string>() + ":" + it.key() &&
              it.value()
                      .value("storage_publication", Json::object())
                      .value("status", std::string{}) == "verified")
            return TrainingArtifactOutput(store, stage, it.key());
      }
  }
  throw std::invalid_argument("Select a verified saved artifact.");
}

Json TrainingExecutorBlocks(const Json &executors) {
  Json blocks = Json::array();
  for (const auto &executor : executors)
    for (const auto &operation : executor.at("operations")) {
      const auto type = "runtime." + executor.at("id").get<std::string>() +
                        "." + operation.at("id").get<std::string>();
      Json fields = Json::array(
          {{{"key", "node_name"},
            {"type", "node"},
            {"label", "Execution node"},
            {"default", ""},
            {"help", "The registered node that runs this operation."}}});
      if (operation.value("category", std::string{}) == "train")
        fields.push_back(
            {{"key", "max_minutes"},
            {"type", "number"},
            {"label", "Time limit · minutes"},
            {"default", 30},
            {"min", 0.01},
            {"max", 10080},
            {"help", "Maximum time for this training action. Steps can finish "
                      "it earlier. GPU checks also use the experiment budget, "
                      "but have no separate time limit."}});
      if (operation.at("resources").at("gpu"))
        fields.push_back({{"key", "gpu_ids"},
                          {"type", "gpus"},
                          {"label", "GPUs"},
                          {"default", Json::array()},
                          {"help", "Only these GPUs are exposed. Model "
                                   "computation requires CUDA."}});
      if (operation.value("category", std::string{}) == "train" &&
          operation.at("resources").at("gpu") &&
          operation.at("resources").value("training_group", false))
        fields.insert(fields.begin(), TrainingPlacementField());
      if (operation.value("check_action", std::string{}) == "evaluate")
        fields.push_back({{"key", "reuse_checked_results"},
                          {"type", "boolean"},
                          {"label", "Reuse matching checked results"},
                          {"default", true},
                          {"help", "Reuse your completed report when the model, "
                                   "data, settings, runtime and devices match. "
                                   "Turn off to run a fresh check."}});
      fields.push_back({{"key", "workspace_disk_gib"}, {"type", "number"},
                        {"label", "Peak workspace space · GiB"}, {"default", 0},
                        {"min", 0}, {"max", 1048576},
                        {"help", "Reserve enough free space for inputs, caches, checkpoints "
                    "and export copies. Zero uses the executor minimum. Active "
                    "Training reservations also count."}});
      fields.push_back({{"key", "parameters"},
                        {"type", "schema"},
                        {"label", "Operation settings"},
                        {"default", Json::object()},
                        {"schema", operation.at("parameters")},
                        {"help", "Settings declared by this executor. Each "
                                 "field explains its effect and limits."}});
      if (executor.contains("controller_check")) {
        const auto target = executor.at("controller_check");
        fields[0]["label"] = "Target node · " + target.at("name").get<std::string>();
        fields[0]["help"] = "Copy selected checked inputs to this controller's "
                            "node, then run its approved CUDA check. GPU use "
                            "stays in this experiment's shared budget.";
      }
      auto inputs = operation.at("inputs");
      for (auto &port : inputs)
        port["required"] = port.value("required", true);
      inputs.push_back(
          {{"key", "after"},
           {"type", "report"},
           {"required", false},
           {"description",
            "Wait for this action or condition before starting."}});
      blocks.push_back(
          {{"type", type},
           {"version", 1},
           {"label", operation.at("label")},
           {"description", operation.at("description")},
           {"inputs", inputs},
           {"outputs", operation.at("outputs")},
           {"output", operation.at("outputs")[0].at("type")},
           {"controller_check", executor.value("controller_check", Json(nullptr))},
           {"fields", fields},
           {"executor_id", executor.at("id")},
           {"category", operation.value("category", "process")},
           {"completion_policy",
            operation.value("category", std::string{}) == "train"
                ? "training_limit"
                : "until_result"},
           {"metrics", operation.value("metrics", Json::array())}});
    }
  return blocks;
}
} // namespace naim::controller
