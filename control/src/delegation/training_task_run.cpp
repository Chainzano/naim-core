#include "naim/control/delegation/training_task_run.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <thread>
#include <utility>

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr auto kPollInterval = std::chrono::milliseconds(100);
constexpr auto kStopLimit = std::chrono::seconds(5);

}  // namespace

TrainingTaskRun::TrainingTaskRun(const LocalExecutor& local, json profile, const json& task,
                                 json request)
    : local_(local), profile_(std::move(profile)) {
  request["output_name"] = task.at("id");
  request.erase("operator_username");
  request["gpu_budget_hours"] = GpuBudgetHours(profile_, task);
  const auto draft =
      local_.Call(profile_, "POST", "/api/v1/training/drafts", request).at("draft");
  draft_id_ = draft.at("id").get<std::string>();
  revision_ = draft.at("revision").get<int>();
  run_id_ = "wf-" + draft_id_.substr(6) + "-r" + std::to_string(revision_);
}

json TrainingTaskRun::Execute(const TaskDelegation::Emit& emit,
                              const TaskDelegation::Cancelled& cancelled) {
  try {
    Start(emit);
    auto result = Follow(emit, cancelled);
    if (result.is_null()) {
      Stop();
      result = {{"run_id", run_id_}, {"status", "stopped"}};
    }
    return result;
  } catch (...) {
    if (!ended_) {
      try {
        Stop();
      } catch (...) {
        throw TaskDelegationError("executor_state_unknown",
                                  "The Training outcome needs reconciliation.");
      }
    }
    throw;
  }
}

void TrainingTaskRun::Start(const TaskDelegation::Emit& emit) const {
  const auto started =
      local_.Call(profile_, "POST", "/api/v1/training/drafts/" + draft_id_ + "/start",
                  {{"revision", revision_}});
  if (started.at("run").at("id") != run_id_) {
    throw TaskDelegationError("executor_state_unknown",
                              "The Training run receipt is mismatched.");
  }
  if (!emit({{"run_id", run_id_}})) {
    throw TaskDelegationError("stream_backpressure", "The task progress consumer stopped.");
  }
}

json TrainingTaskRun::Follow(const TaskDelegation::Emit& emit,
                             const TaskDelegation::Cancelled& cancelled) {
  std::optional<std::string> previous;
  while (!cancelled()) {
    const auto run = ReadRun();
    const auto status = run.value("status", std::string{});
    CheckCapacity(run);
    if (HasEnded(status)) {
      ended_ = true;
      if (status != "completed") {
        throw TaskDelegationError("training_failed",
                                  "The registered Training workflow did not complete.");
      }
      return Result(run);
    }
    if (status != previous) {
      if (!emit({{"run_id", run_id_}, {"status", status}})) {
        throw TaskDelegationError("stream_backpressure", "The task progress consumer stopped.");
      }
      previous = status;
    }
    std::this_thread::sleep_for(kPollInterval);
  }
  return nullptr;
}

void TrainingTaskRun::Stop() {
  (void)local_.Call(profile_, "POST", "/api/v1/training/runs/" + run_id_ + "/stop",
                    json::object());
  const auto deadline = std::chrono::steady_clock::now() + kStopLimit;
  while (std::chrono::steady_clock::now() < deadline) {
    if (HasEnded(ReadRun().value("status", std::string{}))) {
      ended_ = true;
      return;
    }
    std::this_thread::sleep_for(kPollInterval);
  }
  throw TaskDelegationError("executor_state_unknown", "The Training stop needs reconciliation.");
}

json TrainingTaskRun::ReadRun() const {
  return local_.Call(profile_, "GET", "/api/v1/training/runs/" + run_id_, json::object())
      .at("run");
}

json TrainingTaskRun::Result(const json& run) const {
  json outputs = json::array();
  for (const auto& stage : run.value("stages", json::array())) {
    const auto values =
        stage.value("result", json::object()).value("outputs", json::object());
    if (!values.is_object()) {
      continue;
    }
    for (const auto& [port, descriptor] : values.items()) {
      json item = {{"port", port}};
      if (descriptor.is_object()) {
        for (const auto* field :
             {"artifact_id", "version_id", "id", "kind", "sha256", "size_bytes"}) {
          if (descriptor.contains(field) && descriptor.at(field).is_primitive()) {
            item[field] = descriptor.at(field);
          }
        }
      }
      outputs.push_back(std::move(item));
    }
  }
  return {{"run_id", run_id_},
          {"status", "completed"},
          {"outputs", outputs},
          {"completed_stages", run.value("completed_stages", 0)},
          {"total_stages", run.value("total_stages", 0)}};
}

// The existing receiver-side key allowance and experiment ledger remain the
// spending authority. A sender cannot extend this local template's budget.
double TrainingTaskRun::GpuBudgetHours(const json& profile, const json& task) {
  const double configured = profile.at("request_template").value("gpu_budget_hours", 0.0);
  const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
  const double remaining =
      std::max<std::int64_t>(0, task.at("deadline_ms").get<std::int64_t>() - now) / 3600000.0;
  return std::min(configured, remaining);
}

void TrainingTaskRun::CheckCapacity(const json& run) {
  for (const auto& stage : run.value("stages", json::array())) {
    if (stage.contains("resource_wait") || stage.contains("budget_wait")) {
      throw TaskDelegationError("no_capacity",
                                "The computation cannot wait for resources or budget.");
    }
  }
}

bool TrainingTaskRun::HasEnded(const std::string& status) {
  return status == "stopped" || status == "failed" || status == "completed";
}

}  // namespace naim::controller
