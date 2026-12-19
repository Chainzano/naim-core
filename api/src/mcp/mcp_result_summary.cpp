#include "naim/api/mcp/mcp_result_summary.h"

#include <utility>

namespace naim::controller {

void McpResultSummary::Apply(const std::string& operation, const Json& options, Json& result) {
  const bool detail = options.value("detail", false);
  if (operation == "storage.resources") {
    KeepDatasets(result);
  }
  if (!detail) {
    ShortenCatalog(operation, result);
  }
  if (!detail && (operation == "training.resources" || operation == "storage.resources")) {
    ShortenResources(result);
  }
  for (const auto& [name, list] :
       {std::pair{"training.plans", "plans"}, std::pair{"training.executors", "executors"}}) {
    if (operation == name && result.contains(list)) {
      KeepType(result[list], "id", options);
      if (!detail) {
        ShortenPlans(result[list]);
      }
    }
  }
  if (operation == "training.blocks" && result.contains("blocks")) {
    KeepType(result["blocks"], "type", options);
    if (!detail) {
      SelectInList(result, "blocks",
                   {"type", "title", "description", "category", "inputs", "outputs"});
      SelectInList(result, "templates", {"id", "name", "gpu_budget_hours"});
    }
  }
  if (!detail && result.contains("run")) {
    ShortenRun(result["run"]);
  }
  if (!detail && operation == "training.results" && result.contains("results")) {
    ShortenResults(result["results"]);
  }
}

McpResultSummary::Json McpResultSummary::Select(const Json& item, const Fields fields) {
  Json summary = Json::object();
  for (const auto* field : fields) {
    if (item.contains(field)) {
      summary[field] = item.at(field);
    }
  }
  return summary;
}

void McpResultSummary::SelectInList(Json& result, const char* name, const Fields fields) {
  if (!result.contains(name) || !result.at(name).is_array()) {
    return;
  }
  for (auto& item : result[name]) {
    item = Select(item, fields);
  }
}

void McpResultSummary::KeepType(Json& items, const char* field, const Json& options) {
  const auto type = options.value("type", std::string{});
  if (type.empty()) {
    return;
  }
  Json kept = Json::array();
  for (auto& item : items) {
    if (item.value(field, std::string{}) == type) {
      kept.push_back(std::move(item));
    }
  }
  items = std::move(kept);
}

void McpResultSummary::KeepDatasets(Json& result) {
  Json storage{{"datasets", result.value("datasets", Json::array())},
               {"storage_nodes", result.value("storage_nodes", Json::array())}};
  for (const auto* field : {"native_sources", "artifacts"}) {
    storage[field] = Json::array();
    for (const auto& item : result.value(field, Json::array())) {
      if (item.value("kind", std::string{}) == "dataset") {
        storage[field].push_back(item);
      }
    }
  }
  result = std::move(storage);
}

void McpResultSummary::ShortenCatalog(const std::string& operation, Json& result) {
  if (operation == "models.list") {
    SelectInList(result, "items",
                 {"id", "name", "kind", "format", "quantization", "size_bytes", "node_name",
                  "path", "sha256", "source_run_id", "model_status", "copy_available",
                  "automatic_selection_eligible", "deletable", "metadata", "metadata_revision"});
  }
  if (operation == "models.list" || operation == "models.jobs") {
    SelectInList(result, "jobs",
                 {"id", "model_id", "job_kind", "node_name", "status", "phase", "bytes_done",
                  "bytes_total", "error_message", "can_stop", "can_resume", "can_delete",
                  "can_hide"});
  }
  if (operation == "skills.list") {
    SelectInList(result, "skills",
                 {"id", "name", "group_path", "kind", "usage_summary", "current_version",
                  "blocked_reason", "review_status", "internal", "plane_names"});
  }
}

void McpResultSummary::ShortenResources(Json& result) {
  for (const auto* name : {"models", "datasets", "artifacts", "checkpoint_jobs", "native_sources",
                           "packages", "completed_runs"}) {
    if (!result.contains(name) || !result.at(name).is_array()) {
      continue;
    }
    for (auto& item : result[name]) {
      item = ShortResource(item);
    }
  }
}

McpResultSummary::Json McpResultSummary::ShortResource(const Json& item) {
  auto summary =
      Select(item, {"id", "name", "kind", "format", "sha256", "size_bytes", "file_count",
                    "node_name", "storage_node", "source_run_id", "source_run_name", "job_id",
                    "connected", "available", "lifecycle", "calibrated", "dataset_id",
                    "dataset_version"});
  if (item.contains("artifact")) {
    summary.update(Select(item.at("artifact"), {"kind", "format", "sha256", "size_bytes"}));
  }
  if (item.contains("replicas")) {
    summary["locations"] = Json::array();
    for (const auto& copy : item.at("replicas")) {
      summary["locations"].push_back(
          {{"node_name", copy.at("node_name")}, {"state", copy.at("state")}});
    }
  }
  return summary;
}

void McpResultSummary::ShortenPlans(Json& items) {
  for (auto& item : items) {
    auto summary = Select(item, {"id", "label", "description", "available", "budget_hint_hours",
                                 "version", "families", "image"});
    if (item.contains("operations")) {
      summary["operations"] = Json::array();
      for (const auto& operation : item.at("operations")) {
        summary["operations"].push_back(operation.at("id"));
      }
    }
    item = std::move(summary);
  }
}

// Complete graphs and executor manifests are only in a detailed result, so
// that a read of the progress is small.
void McpResultSummary::ShortenRun(Json& run) {
  run.erase("graph");
  run.erase("executors");
  run.erase("catalogue");
  if (!run.contains("stages")) {
    return;
  }
  for (auto& stage : run["stages"]) {
    stage = ShortStage(stage);
  }
}

McpResultSummary::Json McpResultSummary::ShortStage(const Json& stage) {
  auto summary =
      Select(stage, {"key", "label", "type", "status", "phase", "job_id", "job_ids", "attempt",
                     "reused", "manual_status", "progress_percent", "latest_metrics",
                     "error_message", "budget_wait", "resource_wait", "cleanup_plan_id"});
  if (stage.contains("result")) {
    summary["result"] = Select(stage.at("result"),
                               {"sha256", "kind", "format", "complete", "library_run_id",
                                "library_name", "workflow_result_id", "selection", "goal"});
  }
  if (stage.contains("cleanup_progress")) {
    summary["cleanup_progress"] =
        Select(stage.at("cleanup_progress"), {"plan_id", "state", "complete"});
  }
  return summary;
}

void McpResultSummary::ShortenResults(Json& results) {
  for (auto& item : results) {
    if (!item.contains("result") || !item.at("result").is_object()) {
      continue;
    }
    const auto& full = item.at("result");
    auto summary = Select(full, {"sha256", "kind", "format", "complete", "library_run_id",
                                 "library_name", "workflow_result_id", "selection", "goal",
                                 "model_status", "missing_measurements"});
    summary["detail_fields"] = Json::array();
    for (const auto& [field, value] : full.items()) {
      summary["detail_fields"].push_back(field);
    }
    item["result"] = std::move(summary);
  }
}

}  // namespace naim::controller
