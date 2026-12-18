#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "naim/runtime/office/office_agent_profiler.h"
#include "naim/runtime/office/office_agent_runner.h"
#include "naim/runtime/office/office_config.h"
#include "naim/runtime/office/office_goal_card.h"
#include "naim/runtime/office/office_model.h"
#include "naim/runtime/office/office_orchestrator.h"
#include "naim/runtime/office/office_policy.h"
#include "naim/runtime/office/office_reflection.h"
#include "naim/runtime/office/office_reflection_executor.h"
#include "naim/runtime/office/office_reflection_tools.h"
#include "naim/runtime/office/office_store.h"

namespace naim::office {

// Runs the office: one orchestrator job at a time, at most
// `limits.max_active_workers` worker agents at the same time, one
// interpretation of an `office.agents` text at a time, one goal card at a
// time, and one office reflection action at a time. It makes the regular
// reflection goals, returns expired leases to the board and moves waiting
// tasks to ready.
class OfficeScheduler final {
 public:
  OfficeScheduler(OfficeStore& store, OfficeModel& model, OfficeReflectionTools& tools,
                  const OfficeConfig& config, const std::string& plane_name);
  ~OfficeScheduler();

  OfficeScheduler(const OfficeScheduler&) = delete;
  OfficeScheduler& operator=(const OfficeScheduler&) = delete;

  void Start();
  // Stops new work and waits a short time for running turns.
  void Stop();
  void Wake();
  int ActiveWorkers() const;
  bool OrchestratorBusy() const;

  // An approved action that no application runs in this time fails.
  static constexpr auto kActionTimeout = std::chrono::minutes(15);

 private:
  struct Worker {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };

  void Loop();
  void Tick();
  void Launch(std::function<void()> work);
  void JoinFinished();
  void InterpretProfile(const nlohmann::json& job);
  void WriteCard(const nlohmann::json& job);

  OfficeStore& store_;
  const OfficeConfig& config_;
  OfficePolicy policy_;
  OfficeOrchestrator orchestrator_;
  OfficeAgentRunner runner_;
  OfficeAgentProfiler profiler_;
  OfficeGoalCard card_writer_;
  OfficeReflection reflection_;
  OfficeReflectionExecutor reflection_executor_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stop_ = false;
  bool woken_ = false;
  std::thread loop_thread_;
  std::list<Worker> workers_;
  std::atomic<int> active_workers_{0};
  std::atomic<bool> orchestrator_busy_{false};
  std::atomic<bool> profile_busy_{false};
  std::atomic<bool> card_busy_{false};
  std::atomic<bool> reflection_busy_{false};
  std::chrono::steady_clock::time_point last_reap_{};
  std::chrono::steady_clock::time_point last_prune_{};
};

}  // namespace naim::office
