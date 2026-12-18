#pragma once

#include <cstdint>
#include <limits>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace naim::controller {

// This report describes measurements. It does not grant model acceptance.
inline nlohmann::json TrainingModelReport(const nlohmann::json &model,
                                          const nlohmann::json &checks) {
  using Json = nlohmann::json;
  if (!checks.is_array() || checks.empty())
    throw std::invalid_argument("Connect at least one complete model check.");
  Json size = nullptr;
  std::string quantization;
  Json measurements = Json::array();
  for (const auto &check : checks) {
    const auto metrics = check.value("evaluation", Json::object());
    if (!check.value("complete", metrics.value("complete", false)))
      throw std::invalid_argument(
          "Model reports require complete measurements.");
    const auto candidate = check.value("candidate_id", std::string{});
    const auto evaluated =
        check.value("evaluated_model_result_id", std::string{});
    if ((candidate.empty() && evaluated.empty()) ||
        (!candidate.empty() &&
         candidate != model.value("sha256", std::string{})) ||
        (!evaluated.empty() &&
         evaluated != model.value("workflow_result_id", std::string{})))
      throw std::invalid_argument("Connect measurements for this exact model.");
    const auto bytes = check.value("model_size_bytes", Json());
    if (!bytes.is_null()) {
      if (!bytes.is_number_integer() || bytes.get<double>() <= 0)
        throw std::invalid_argument(
            "Measured model size must be positive bytes.");
      if (!size.is_null() && size != bytes)
        throw std::invalid_argument("Model checks disagree on package size.");
      size = bytes;
    }
    const auto method = check.value("quantization", std::string{});
    if (!method.empty()) {
      if (!quantization.empty() && quantization != method)
        throw std::invalid_argument("Model checks disagree on quantization.");
      quantization = method;
    }
    Json row = {
        {"node_name", check.value("node_name", std::string{})},
        {"split", check.value("split", std::string{})},
        {"evaluation", metrics},
        {"hardware",
         check.value("hardware", metrics.value("hardware", Json::object()))}};
    for (const auto *key :
         {"job_id", "dataset_manifest_sha256", "storage_publication",
          "precision", "process_peak_rss_bytes", "load_and_warmup_seconds"})
      if (check.contains(key))
        row[key] = check.at(key);
    measurements.push_back(std::move(row));
  }
  if (size.is_null() && model.value("artifact_contract_version", 0) == 2 &&
      model.contains("size_bytes")) {
    const auto &bytes = model.at("size_bytes");
    if (!bytes.is_number_integer() || bytes.get<double>() <= 0)
      throw std::invalid_argument(
          "The checked package size must be positive bytes.");
    size = bytes;
  }
  if (size.is_null() && model.contains("files") &&
      model.at("files").is_array()) {
    std::uint64_t total = 0;
    bool measured = model.at("files").is_array() && !model.at("files").empty();
    for (const auto &file : model.at("files")) {
      if (!file.contains("size_bytes") ||
          !file.at("size_bytes").is_number_integer() ||
          file.at("size_bytes").get<double>() < 0) {
        measured = false;
        break;
      }
      const auto bytes = file.at("size_bytes").get<std::uint64_t>();
      if (bytes > std::numeric_limits<std::uint64_t>::max() - total)
        throw std::invalid_argument(
            "The model file sizes exceed the report limit.");
      total += bytes;
    }
    if (measured)
      size = total;
  }
  Json identity = Json::object();
  for (const auto *key : {"model_id", "sha256", "workflow_result_id", "format",
                          "family", "library_name", "model_path", "goal",
                          "calibration", "selection", "storage_publication"})
    if (model.contains(key))
      identity[key] = model.at(key);
  Json missing = Json::array();
  if (size.is_null())
    missing.push_back("Package size has not been measured.");
  if (quantization.empty())
    missing.push_back("Loaded-model quantization has not been reported.");
  for (const auto &row : measurements)
    if (row.at("hardware").empty()) {
      missing.push_back("A connected check has no hardware measurements.");
      break;
    }
  return {{"schema_version", 1},
          {"kind", "report"},
          {"format", "naim-model-report-v1"},
          {"complete", true},
          {"model", identity},
          {"package",
           {{"size_bytes", size},
            {"quantization",
             quantization.empty() ? Json(nullptr) : Json(quantization)}}},
          {"measurements", measurements},
          {"missing_measurements", missing},
          {"memory_scope",
           "Observed process RAM and Torch allocator peaks. These "
           "are not guaranteed minimum machine requirements."}};
}

} // namespace naim::controller
