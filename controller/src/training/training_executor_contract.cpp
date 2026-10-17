#include "training/training_executor_contract.h"
#include <algorithm>
#include <nlohmann/json-schema.hpp>
#include <set>
#include <stdexcept>

namespace naim::controller {
using Json = nlohmann::json;
namespace {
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
Json Validate(const Json &schema, const Json &value) {
  nlohmann::json_schema::json_validator validator;
  validator.set_root_schema(schema);
  try {
    return validator.validate(value);
  } catch (const std::exception &error) {
    throw std::invalid_argument(error.what());
  }
}
} // namespace

Json ValidateTrainingExecutor(const Json &manifest) {
  static const auto schema = Json::parse(
#include "training_executor_schema.inc"
  );
  Validate(schema, manifest);
  std::set<std::string> operations;
  for (const auto &operation : manifest.at("operations")) {
    if (!operations.insert(operation.at("id")).second)
      throw std::invalid_argument("Executor operation IDs must be distinct.");
    for (const auto *kind : {"inputs", "outputs"}) {
      std::set<std::string> ports;
      for (const auto &port : operation.at(kind))
        if (!ports.insert(port.at("key")).second || port.at("key") == "after")
          throw std::invalid_argument(
              "Operation ports must be distinct and must not use after.");
    }
    LocalSchema(operation.at("parameters"));
    nlohmann::json_schema::json_validator validator;
    validator.set_root_schema(operation.at("parameters"));
    const auto &properties = operation.at("parameters").at("properties");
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
    nlohmann::json_schema::json_validator validator;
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

Json TrainingPlans(const Json &executors) {
  Json result = Json::array();
  for (const auto &executor : executors)
    for (auto plan : executor.value("plans", Json::array())) {
      plan["id"] = executor.at("id").get<std::string>() + "." +
                   plan.at("id").get<std::string>();
      plan["executor_version"] = executor.at("version");
      plan.erase("graph");
      result.push_back(std::move(plan));
    }
  return result;
}

namespace {
Json BindPlan(Json value, const Json &parameters, const std::string &executor,
              unsigned depth = 0) {
  if (depth > 64)
    throw std::invalid_argument("Plan nesting is too deep.");
  if (value.is_object() && value.size() == 1 && value.contains("$input")) {
    const auto key = value.at("$input").get<std::string>();
    if (!parameters.contains(key))
      throw std::invalid_argument("Complete the plan field: " + key);
    return parameters.at(key);
  }
  if (value.is_object() || value.is_array())
    for (auto &item : value)
      item = BindPlan(item, parameters, executor, depth + 1);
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
                          const Json &parameters) {
  for (const auto &executor : executors)
    for (const auto &plan : executor.value("plans", Json::array()))
      if (id == executor.at("id").get<std::string>() + "." +
                    plan.at("id").get<std::string>()) {
        const auto values = TrainingExecutorParameters(plan, parameters);
        return {
            {"graph", BindPlan(plan.at("graph"), values, executor.at("id"))},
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
    const auto relative = path.lexically_relative(
        std::filesystem::path(storage_root).lexically_normal());
    if (!path.is_absolute() || path == "/" || relative.empty() ||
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
                                   Json &configuration, bool gpu) {
  configuration["executor_archives"] = Json::array();
  for (auto &input : inputs) {
    if (!input.is_object() || !input.contains("path") ||
        !input.contains("node_name"))
      continue;
    if (input.at("node_name") == node)
      continue;
    if (gpu)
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
    configuration["executor_archives"].push_back(
        {{"storage_node_name", host->node_name},
         {"archive_path",
          (std::filesystem::path(storage_root) / relative).string()},
         {"archive_sha256", digest},
         {"cache_root", cache}});
    input["transfer"] = {{"archive_path", cache + "/artifact.tar"},
                         {"archive_sha256", digest}};
  }
}

Json TrainingControlBlocks() {
  return Json::array(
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
}

Json TrainingArtifactResources(ControllerStore &store) {
  Json artifacts = Json::array();
  for (const auto &record : store.LoadModelTrainingRuns()) {
    const auto run = Json::parse(record.payload_json);
    if (run.value("hidden", false))
      continue;
    for (const auto &stage : run.value("stages", Json::array())) {
      if (stage.value("manual_status", std::string{}) != "completed")
        continue;
      const auto result = stage.value("result", Json::object());
      const auto outputs = result.value("outputs", Json::object());
      for (auto it = outputs.begin(); it != outputs.end(); ++it) {
        const auto &artifact = it.value();
        if (!artifact.contains("path") ||
            artifact.value("storage_publication", Json::object())
                    .value("status", std::string{}) != "verified")
          continue;
        const auto id = run.at("id").get<std::string>() + ":" +
                        stage.at("key").get<std::string>() + ":" + it.key();
        artifacts.push_back(
            {{"id", id},
             {"name", run.value("output_name", std::string{}) + " · " +
                          stage.value("label", std::string{}) + " · " +
                          it.key()},
             {"kind", artifact.at("kind")},
             {"sha256", artifact.at("sha256")},
             {"node_name", artifact.at("node_name")},
             {"size_bytes", artifact.value("size_bytes", 0)},
             {"storage_node",
              artifact.at("storage_publication").at("node_name")}});
      }
    }
  }
  return artifacts;
}

Json TrainingArtifact(ControllerStore &store, const std::string &id) {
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
            return it.value();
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
            {"help", "The registered node that runs this operation."}},
           {{"key", "max_minutes"},
            {"type", "number"},
            {"label", "Maximum duration"},
            {"default", 30},
            {"min", 0.01},
            {"max", 10080},
            {"help", "Wall time for this operation, including loading, checks "
                     "and export. GPU allocation is charged while held."}}});
      if (operation.at("resources").at("gpu"))
        fields.push_back({{"key", "gpu_ids"},
                          {"type", "gpus"},
                          {"label", "GPUs"},
                          {"default", Json::array()},
                          {"help", "Only these GPUs are exposed. Model "
                                   "computation requires CUDA."}});
      fields.push_back({{"key", "parameters"},
                        {"type", "schema"},
                        {"label", "Operation settings"},
                        {"default", Json::object()},
                        {"schema", operation.at("parameters")},
                        {"help", "Settings declared by this executor. Each "
                                 "field explains its effect and limits."}});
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
           {"fields", fields},
           {"executor_id", executor.at("id")},
           {"category", operation.value("category", "train")},
           {"metrics", operation.value("metrics", Json::array())}});
    }
  return blocks;
}
} // namespace naim::controller
