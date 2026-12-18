#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/runtime/office/office_config.h"
#include "naim/runtime/office/office_model.h"
#include "naim/runtime/office/office_store.h"

namespace naim::office {

// The orchestrator of the plane office. It is the only identity that speaks
// to the user. It runs on events: it plans a new goal, checks a dangerous
// action, answers a question of a worker (or gives it to the user), and
// merges the task results into the goal result.
class OfficeOrchestrator final {
 public:
  OfficeOrchestrator(OfficeStore& store, OfficeModel& model, const OfficeConfig& config,
                     std::string plane_name);

  // Runs one job from OfficeStore::NextOrchestratorJob.
  void Run(const nlohmann::json& job);

  static constexpr int kMaxFailures = 3;

 private:
  void Plan(const nlohmann::json& goal);
  void Merge(const nlohmann::json& goal);
  // The merge turn of a goal with a result schema: the answer is the result,
  // with the schema as structured output.
  void MergeWithSchema(const nlohmann::json& goal, const nlohmann::json& tasks);
  void Check(const nlohmann::json& action);
  void Answer(const nlohmann::json& message);
  // One model turn for a goal with the structured output `response_format`.
  // Returns null when the turn failed.
  std::optional<nlohmann::json> Ask(const std::string& goal_id, const std::string& instruction,
                                    const nlohmann::json& input,
                                    const nlohmann::json& response_format);
  // Adds valid tasks of the model to the goal. New roles wait for approval.
  int AddPlannedTasks(const std::string& goal_id, const nlohmann::json& plan);
  // The goal result as stored text. With a result schema, the result must be
  // a JSON object (or its text) that matches the schema, else no value. It
  // writes no log, because the value can contain private data.
  static std::optional<std::string> GoalResult(const nlohmann::json& goal,
                                               const nlohmann::json& value);
  // The result of the only last task of a goal with a result schema, when
  // all tasks are done and the result matches; else no value.
  static std::optional<std::string> SinkResult(const nlohmann::json& goal);
  std::string SystemPrompt() const;
  nlohmann::json RoleCatalog() const;
  nlohmann::json ToolCatalog() const;

  OfficeStore& store_;
  OfficeModel& model_;
  const OfficeConfig& config_;
  std::string plane_name_;
};

}  // namespace naim::office
