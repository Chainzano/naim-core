#pragma once

#include <nlohmann/json.hpp>

namespace naim {

// A failed preparation or check has no learned state to recover. The caller
// must still confirm its worker receipt, canonical sources and stopped process.
inline bool MayDiscardUnpublishedExecutorWork(const nlohmann::json &config,
                                              const nlohmann::json &report) {
  using Json = nlohmann::json;
  if (!config.is_object() || !report.is_object())
    return false;
  const auto status = report.value("status", Json());
  if (status != "failed" && status != "stopped")
    return false;
  const auto outputs = report.value("outputs", Json::object());
  if (!outputs.is_object() || !outputs.empty())
    return false;
  for (const auto *field : {"checkpoints", "materialized_replicas"}) {
    const auto value = report.value(field, Json::array());
    if (!value.is_array() || !value.empty())
      return false;
  }
  const auto recovery = report.value("checkpoint_recovery", Json::object());
  if (!recovery.is_object() || !recovery.empty())
    return false;
  const auto devices = config.value("gpu_ids", Json::array());
  const auto count = report.value("gpu_count", Json());
  if (!devices.is_array() || !count.is_number_integer() || count < 0 ||
      count != devices.size())
    return false;
  const auto manifest = config.value("executor_manifest", Json::object());
  if (!manifest.is_object())
    return false;
  const auto operations = manifest.value("operations", Json::array());
  if (!operations.is_array())
    return false;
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
      return false;
    if (manifest.value("id", Json()) == "naim-files" &&
        operation.value("id", Json()) == "materialize" && devices.empty())
      return ports.size() == 1 && ports[0].is_object() &&
             ports[0].value("type", Json()) == "artifact";
    const auto category = operation.value("category", Json());
    if (category != "prepare" && category != "evaluate" && category != "verify")
      return false;
    for (const auto &port : ports) {
      if (!port.is_object())
        return false;
      const auto type = port.value("type", Json());
      if (type != "report" && type != "dataset" && type != "cache")
        return false;
    }
    return true;
  }
  return false;
}

} // namespace naim
