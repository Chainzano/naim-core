#pragma once

#include "naim/security/crypto_utils.h"
#include <nlohmann/json.hpp>
#include <string>

namespace naim {

// An older worker cannot check the approved file list. The separate identity
// makes it reject an operator release.
inline std::string TrainingWorkspaceReleaseKey(const nlohmann::json &plan) {
  const std::string scope =
      plan.contains("operator_release") ? "operator-release\n" : "";
  return ComputeSha256Hex(scope + plan.dump());
}

// The runner writes this receipt if a stop arrives before the executor starts.
// The receipt is not sufficient: the worker must also inspect the workspace.
inline bool ReportsNoExecutorStart(const nlohmann::json &report) {
  using Json = nlohmann::json;
  if (!report.is_object() || report.contains("executor_id") ||
      report.value("status", Json()) != "failed" ||
      report.value("compute_status", Json()) != "stopped" ||
      report.value("stop_reason", Json()) != "operator_stop")
    return false;
  for (const auto *field : {"outputs", "checkpoints", "materialized_replicas",
                            "checkpoint_recovery"}) {
    const auto value = report.value(field, Json::array());
    if (!value.is_structured() || !value.empty())
      return false;
  }
  return true;
}

// A failed preparation or check has no learned state to recover. The caller
// must still confirm its worker receipt, canonical sources and stopped process.
enum class UnpublishedExecutorWork { keep, materialization, calculation };

inline UnpublishedExecutorWork
ClassifyUnpublishedExecutorWork(const nlohmann::json &config,
                                const nlohmann::json &report) {
  using Json = nlohmann::json;
  if (!config.is_object() || !report.is_object())
    return UnpublishedExecutorWork::keep;
  const auto status = report.value("status", Json());
  if (status != "failed" && status != "stopped")
    return UnpublishedExecutorWork::keep;
  const auto outputs = report.value("outputs", Json::object());
  if (!outputs.is_object() || !outputs.empty())
    return UnpublishedExecutorWork::keep;
  for (const auto *field : {"checkpoints", "materialized_replicas"}) {
    const auto value = report.value(field, Json::array());
    if (!value.is_array() || !value.empty())
      return UnpublishedExecutorWork::keep;
  }
  const auto recovery = report.value("checkpoint_recovery", Json::object());
  if (!recovery.is_object() || !recovery.empty())
    return UnpublishedExecutorWork::keep;
  const auto devices = config.value("gpu_ids", Json::array());
  const auto count = report.value("gpu_count", Json());
  if (!devices.is_array() || !count.is_number_integer() || count < 0 ||
      count != devices.size())
    return UnpublishedExecutorWork::keep;
  const auto manifest = config.value("executor_manifest", Json::object());
  if (!manifest.is_object())
    return UnpublishedExecutorWork::keep;
  const auto operations = manifest.value("operations", Json::array());
  if (!operations.is_array())
    return UnpublishedExecutorWork::keep;
  for (const auto &operation : operations) {
    if (!operation.is_object() ||
        operation.value("id", Json()) !=
            config.value("executor_operation", Json()))
      continue;
    const auto resources = operation.value("resources", Json::object());
    const auto ports = operation.value("outputs", Json::array());
    if (!resources.is_object() ||
        resources.value("gpu", Json()) != !devices.empty() ||
        !ports.is_array() || ports.empty())
      return UnpublishedExecutorWork::keep;
    if (manifest.value("id", Json()) == "naim-files" &&
        operation.value("id", Json()) == "materialize" && devices.empty())
      return ports.size() == 1 && ports[0].is_object() &&
                     ports[0].value("type", Json()) == "artifact"
                 ? UnpublishedExecutorWork::materialization
                 : UnpublishedExecutorWork::keep;
    const auto category = operation.value("category", Json());
    if (category != "prepare" && category != "evaluate" && category != "verify")
      return UnpublishedExecutorWork::keep;
    for (const auto &port : ports) {
      if (!port.is_object())
        return UnpublishedExecutorWork::keep;
      const auto type = port.value("type", Json());
      if (type != "report" && type != "dataset" && type != "cache")
        return UnpublishedExecutorWork::keep;
    }
    return UnpublishedExecutorWork::calculation;
  }
  return UnpublishedExecutorWork::keep;
}

} // namespace naim
