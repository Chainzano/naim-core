#include "training/training_recovery.h"
#include "training/training_artifacts.h"

#include <algorithm>
#include <functional>
#include <set>
#include <stdexcept>
#include <vector>

namespace naim::controller {
namespace {
using Json = nlohmann::json;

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
        if (selected_config.at("executor_manifest").at("image") !=
                config.at("executor_manifest").at("image") ||
            selected_config.at("executor_operation") !=
                config.at("executor_operation"))
          throw std::invalid_argument(
              "This saved state uses a different pinned runtime or operation.");
        const auto artifact = ResolveTrainingRecoveryInput(
            store, stage, selected_config, job.at("node_name"), mode, version);
        option["input_key"] =
            TrainingRecoveryPort(selected_config, artifact, mode);
        if (mode == "full_state") {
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
} // namespace naim::controller
