#include "naim/control/training/training_recovery.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/training/training_artifacts.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/security/crypto_utils.h"

#include <algorithm>
#include <functional>
#include <set>
#include <stdexcept>
#include <vector>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
Json ExecutorVersion(const Json &manifest, const Json &configuration,
                     bool original);

Json Operation(const Json &config) {
  for (const auto &operation : config.at("executor_manifest").at("operations"))
    if (operation.at("id") == config.at("executor_operation"))
      return operation;
  throw std::invalid_argument(
      "This attempt has no recorded executor operation.");
}

Json InputReferences(const Json &inputs) {
  Json references = Json::array();
  std::size_t count = 0;
  std::function<void(const std::string &, const Json &, int)> add =
      [&](const std::string &key, const Json &value, int depth) {
        if (++count > 4096 || depth >= 32)
          throw std::invalid_argument("The recovery input graph is too large.");
        if (value.is_array()) {
          for (std::size_t i = 0; i < value.size(); ++i)
            add(key + "." + std::to_string(i), value[i], depth + 1);
        } else if (value.is_object() && value.contains("path")) {
          references.push_back(
              {{"key", key},
               {"kind", value.at("kind")},
               {"format", value.value("format", std::string{})},
               {"sha256", value.at("sha256")}});
        }
      };
  for (auto input = inputs.begin(); input != inputs.end(); ++input)
    if (input.key() != "checkpoint")
      add(input.key(), input.value(), 0);
  return references;
}

bool SavedVersion(const Json &stage, const std::string &version,
                  const std::string &kind) {
  for (const auto &outputs : stage.value("recovery_outputs", Json::object()))
    for (const auto &output : outputs)
      if (output.value("sha256", std::string{}) == version &&
          output.value("kind", std::string{}) == kind)
        return true;
  return false;
}
} // namespace

std::string TrainingRecoveryPort(const Json &config, const Json &artifact,
                                 const std::string &mode) {
  if (mode != "full_state" && mode != "weights_only")
    throw std::invalid_argument(
        "Choose complete state or new optimization from model weights.");
  const auto kind = mode == "full_state" ? "checkpoint" : "model";
  if (artifact.value("kind", std::string{}) != kind ||
      artifact.value("artifact_contract_version", 0) != 2)
    throw std::invalid_argument(
        "Select a checked version of the required recovery type.");
  const auto operation = Operation(config);
  std::vector<Json> ports;
  for (const auto &port : operation.at("inputs")) {
    if (port.at("type") == kind && !port.value("multiple", false))
      ports.push_back(port);
    if (mode == "weights_only" && port.at("type") == "checkpoint" &&
        port.value("required", true))
      throw std::invalid_argument("This operation needs complete state and "
                                  "cannot start new optimization.");
  }
  if (mode == "weights_only" && ports.size() > 1)
    std::erase_if(
        ports, [](const Json &port) { return !port.value("required", true); });
  if (ports.size() != 1)
    throw std::invalid_argument(
        "This operation does not declare one recovery input of this type.");
  const auto formats = ports[0].value("formats", Json::array());
  if (!formats.empty() &&
      std::find(formats.begin(), formats.end(),
                artifact.value("format", std::string{})) == formats.end())
    throw std::invalid_argument(
        "The saved format does not match this operation's input.");
  if (mode == "full_state") {
    const auto context = artifact.value("recovery_context", Json::object());
    if (artifact.value("recovery_mode", std::string{}) != "full_state" ||
        !artifact.contains("step") ||
        !artifact.at("step").is_number_integer() ||
        artifact.at("step").get<std::int64_t>() <= 0 ||
        context.value("schema_version", 0) != 2 ||
        context.value("framework", std::string{}).empty())
      throw std::invalid_argument(
          "The saved version has no complete native training state.");
    const Json expected = {
        {"operation", config.at("executor_operation")},
        {"image", config.at("executor_manifest").at("image")},
        {"parameters", config.at("executor_parameters")},
        {"gpu_count", config.at("gpu_ids").size()},
        {"inputs",
         InputReferences(config.value("executor_inputs", Json::object()))}};
    for (auto field = expected.begin(); field != expected.end(); ++field)
      if (!context.contains(field.key()) ||
          context.at(field.key()) != field.value())
        throw std::invalid_argument(
            "Complete-state recovery requires the saved runtime, training "
            "settings, GPU count and input versions.");
  }
  return ports[0].at("key");
}

Json TrainingRecoverySourceConfiguration(ControllerStore &store,
                                         const Json &stage,
                                         const std::string &version) {
  const auto saved = stage.value("recovery_outputs", Json::object());
  for (auto source = saved.begin(); source != saved.end(); ++source) {
    for (const auto &output : source.value()) {
      if (output.value("sha256", std::string{}) != version ||
          output.value("kind", std::string{}) != "checkpoint")
        continue;
      const auto job = store.LoadModelTrainingJob(source.key());
      if (!job || job->runner_profile != "naim-executor")
        throw std::invalid_argument(
            "The original checkpoint-producing attempt is unavailable.");
      return Json::parse(job->training_config_json);
    }
  }
  throw std::invalid_argument(
      "Select a checkpoint from an earlier attempt of this action.");
}

Json ResolveTrainingRecoveryInput(ControllerStore &store, const Json &stage,
                                  const Json &config, const std::string &node,
                                  const std::string &mode,
                                  const std::string &version) {
  const auto kind = mode == "full_state" ? "checkpoint" : "model";
  if (!SavedVersion(stage, version, kind))
    throw std::invalid_argument(
        "Select a saved output from an earlier attempt of this action.");
  auto artifact = TrainingArtifacts(store).Resolve(version, node, false);
  (void)TrainingRecoveryPort(config, artifact, mode);
  return artifact;
}

Json TrainingRecoveryOptions(ControllerStore &store, const Json &stage,
                             const Json &job) {
  Json options = Json::array();
  const auto config = job.value("training_config", Json::object());
  if (!config.contains("executor_manifest"))
    return options;
  std::set<std::pair<std::string, std::string>> seen;
  const auto saved = stage.value("recovery_outputs", Json::object());
  const auto attempts = stage.value("job_ids", Json::array());
  for (auto source = saved.begin(); source != saved.end(); ++source) {
    const auto found =
        std::find(attempts.begin(), attempts.end(), source.key());
    const auto attempt = found == attempts.end()
                             ? 0
                             : std::distance(attempts.begin(), found) + 1;
    for (const auto &output : source.value()) {
      const auto kind = output.value("kind", std::string{});
      if (kind != "checkpoint" && kind != "model")
        continue;
      const std::string mode =
          kind == "checkpoint" ? "full_state" : "weights_only";
      const auto version = output.at("sha256").get<std::string>();
      if (!seen.emplace(mode, version).second)
        continue;
      Json option = {{"mode", mode},
                     {"version", version},
                     {"job_id", source.key()},
                     {"attempt", attempt},
                     {"format", output.value("format", std::string{})},
                     {"step", output.value("step", Json(nullptr))}};
      try {
        auto selected_config =
            mode == "full_state"
                ? TrainingRecoverySourceConfiguration(store, stage, version)
                : config;
        if (selected_config.at("executor_manifest").at("id") !=
                config.at("executor_manifest").at("id") ||
            selected_config.at("executor_operation") !=
                config.at("executor_operation"))
          throw std::invalid_argument(
              "This saved state belongs to a different executor or operation.");
        const auto artifact = ResolveTrainingRecoveryInput(
            store, stage, selected_config, job.at("node_name"), mode, version);
        option["input_key"] =
            TrainingRecoveryPort(selected_config, artifact, mode);
        if (mode == "full_state") {
          option["executor"] = ExecutorVersion(
              selected_config.at("executor_manifest"), selected_config, true);
          option["parameters"] = selected_config.at("executor_parameters");
          option["gpu_count"] = selected_config.at("gpu_ids").size();
        }
        option["compatible"] = true;
      } catch (const std::exception &error) {
        option["compatible"] = false;
        option["reason"] = error.what();
      }
      options.push_back(std::move(option));
    }
  }
  std::stable_sort(options.begin(), options.end(),
                   [](const auto &a, const auto &b) {
                     return a.at("attempt") > b.at("attempt");
                   });
  return options;
}
Json TrainingStageExecutors(const Json &run, const std::string &block) {
  auto executors = run.value("executors", Json::array());
  for (const auto &stage : run.at("stages")) {
    if (stage.at("key") != block || !stage.contains("executor_manifest"))
      continue;
    const auto &selected = stage.at("executor_manifest");
    auto found = std::find_if(
        executors.begin(), executors.end(),
        [&](const Json &value) { return value.at("id") == selected.at("id"); });
    if (found == executors.end())
      throw std::invalid_argument(
          "The selected executor is absent from this run.");
    *found = selected;
    break;
  }
  return executors;
}

namespace {
Json PortContract(Json ports) {
  for (auto &port : ports) {
    port.erase("label");
    port.erase("description");
  }
  std::sort(ports.begin(), ports.end(), [](const Json &a, const Json &b) {
    return a.at("key") < b.at("key");
  });
  return ports;
}
void CompatibleExecutorUpdate(const Json &configuration, const Json &manifest) {
  const auto &original = configuration.at("executor_manifest");
  if (original.at("id") != manifest.at("id") ||
      original.value("families", Json::array()) !=
          manifest.value("families", Json::array()))
    throw std::invalid_argument(
        "Select an update for this executor and model family.");
  const auto before = Operation(configuration);
  auto candidate = configuration;
  candidate["executor_manifest"] = manifest;
  const auto after = Operation(candidate);
  if (PortContract(before.at("inputs")) != PortContract(after.at("inputs")) ||
      PortContract(before.at("outputs")) != PortContract(after.at("outputs")) ||
      before.value("category", std::string("prepare")) !=
          after.value("category", std::string("prepare")) ||
      before.at("resources").at("gpu") != after.at("resources").at("gpu"))
    throw std::invalid_argument(
        "This update changes the action category, ports or CUDA contract. "
        "Create a new plan for it.");
}
Json ExecutorVersion(const Json &manifest, const Json &configuration,
                     bool original) {
  const auto type = "runtime." + manifest.at("id").get<std::string>() + "." +
                    configuration.at("executor_operation").get<std::string>();
  Json definition;
  for (const auto &block : TrainingExecutorBlocks(Json::array({manifest})))
    if (block.at("type") == type)
      definition = block;
  if (definition.is_null())
    throw std::invalid_argument("The executor no longer declares this action.");
  return {{"sha256", naim::ComputeSha256Hex(manifest.dump())},
          {"version", manifest.at("version")},
          {"image", manifest.at("image")},
          {"original", original},
          {"compatible", true},
          {"definition", definition}};
}
} // namespace
Json TrainingExecutorRecoveryVersions(const Json &registered,
                                      const Json &configuration) {
  Json result = Json::array();
  if (!configuration.contains("executor_manifest") ||
      !configuration.contains("executor_operation"))
    return result;
  const auto &original = configuration.at("executor_manifest");
  result.push_back(ExecutorVersion(original, configuration, true));
  for (const auto &manifest : registered) {
    if (manifest.at("id") != original.at("id") || manifest == original)
      continue;
    try {
      auto option = ExecutorVersion(manifest, configuration, false);
      try {
        CompatibleExecutorUpdate(configuration, manifest);
      } catch (const std::exception &error) {
        option["compatible"] = false;
        option["reason"] = error.what();
      }
      result.push_back(std::move(option));
    } catch (const std::exception &) {
    }
  }
  return result;
}
Json ResolveTrainingExecutorUpdate(ControllerStore &store,
                                   const Json &configuration,
                                   const std::string &digest) {
  for (const auto &manifest : TrainingExecutors(store)) {
    if (naim::ComputeSha256Hex(manifest.dump()) != digest)
      continue;
    CompatibleExecutorUpdate(configuration, manifest);
    return manifest;
  }
  throw std::invalid_argument("The registered executor changed. Reload and "
                              "select its current version.");
}

void UpdatePendingTrainingExecutors(Json &run, const std::string &source,
                                    const Json &original, const Json &selected,
                                    int actor_user_id) {
  std::set<std::string> descendants{source};
  bool added = true;
  while (added) {
    added = false;
    for (const auto &edge : run.at("graph").at("edges"))
      if (descendants.contains(edge.at("source").get<std::string>()))
        added |=
            descendants.insert(edge.at("target").get<std::string>()).second;
  }
  descendants.erase(source);
  std::vector<std::size_t> updates;
  for (std::size_t i = 0; i < run.at("stages").size(); ++i) {
    const auto &stage = run.at("stages")[i];
    const auto key = stage.at("key").get<std::string>();
    if (!descendants.contains(key) || !stage.at("job_ids").empty() ||
        stage.value("manual_status", std::string("pending")) != "pending")
      continue;
    const auto &nodes = run.at("graph").at("nodes");
    const auto block =
        std::find_if(nodes.begin(), nodes.end(),
                     [&](const Json &node) { return node.at("id") == key; });
    if (block == nodes.end())
      throw std::invalid_argument("A pending action is missing from the plan.");
    if (!block->at("type").get<std::string>().starts_with("runtime."))
      continue;
    const auto binding = TrainingExecutorOperation(
        TrainingStageExecutors(run, key), block->at("type"));
    if (binding.at("executor") != original)
      continue;
    const Json configuration = {
        {"executor_manifest", original},
        {"executor_operation", binding.at("operation").at("id")}};
    CompatibleExecutorUpdate(configuration, selected);
    auto next_configuration = configuration;
    next_configuration["executor_manifest"] = selected;
    (void)TrainingExecutorParameters(Operation(next_configuration),
                                     block->value("settings", Json::object())
                                         .value("parameters", Json::object()));
    updates.push_back(i);
  }
  const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
  for (const auto i : updates) {
    auto &stage = run["stages"][i];
    stage["executor_manifest"] = selected;
    run["executor_revisions"].push_back(
        {{"block_id", stage.at("key")},
         {"attempt", stage.value("attempt", 0) + 1},
         {"actor_user_id", actor_user_id},
         {"source", "pending_executor_update"},
         {"source_block_id", source},
         {"before", original},
         {"after", selected},
         {"updated_at", now}});
  }
}
} // namespace naim::controller
