#include "naim/runtime/office/office_scheduler.h"

#include <iostream>
#include <utility>

namespace naim::office {

namespace {

constexpr auto kTickInterval = std::chrono::milliseconds(500);
constexpr auto kReapInterval = std::chrono::seconds(5);
constexpr auto kPruneInterval = std::chrono::minutes(1);
constexpr auto kStopWait = std::chrono::seconds(5);

}  // namespace

OfficeScheduler::OfficeScheduler(OfficeStore& store, OfficeModel& model,
                                 OfficeReflectionTools& tools, const OfficeConfig& config,
                                 const std::string& plane_name)
    : store_(store),
      config_(config),
      policy_(config),
      orchestrator_(store, model, config, plane_name),
      runner_(store, model, config, policy_),
      profiler_(model),
      card_writer_(model),
      reflection_(store, config),
      reflection_executor_(store, tools) {}

OfficeScheduler::~OfficeScheduler() { Stop(); }

void OfficeScheduler::Start() {
  if (loop_thread_.joinable()) {
    return;
  }
  loop_thread_ = std::thread([this] { Loop(); });
}

void OfficeScheduler::Stop() {
  {
    std::lock_guard lock(mutex_);
    stop_ = true;
  }
  wake_.notify_all();
  if (loop_thread_.joinable()) {
    loop_thread_.join();
  }
  const auto until = std::chrono::steady_clock::now() + kStopWait;
  while (std::chrono::steady_clock::now() < until) {
    JoinFinished();
    if (workers_.empty()) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  // A model call can last minutes. Its lease returns the task after a
  // restart, so the process does not wait for it.
  for (auto& worker : workers_) {
    worker.thread.detach();
  }
  workers_.clear();
}

void OfficeScheduler::Wake() {
  {
    std::lock_guard lock(mutex_);
    woken_ = true;
  }
  wake_.notify_all();
}

int OfficeScheduler::ActiveWorkers() const {
  return active_workers_.load() + store_.LeasedAppTasks();
}

bool OfficeScheduler::OrchestratorBusy() const { return orchestrator_busy_.load(); }

void OfficeScheduler::Loop() {
  for (;;) {
    {
      std::unique_lock lock(mutex_);
      wake_.wait_for(lock, kTickInterval, [this] { return stop_ || woken_; });
      if (stop_) {
        return;
      }
      woken_ = false;
    }
    try {
      Tick();
    } catch (const std::exception& error) {
      std::cerr << "[naim-office] scheduler tick failed: " << error.what() << "\n";
    }
  }
}

void OfficeScheduler::Launch(std::function<void()> work) {
  auto done = std::make_shared<std::atomic<bool>>(false);
  workers_.push_back(Worker{std::thread([work = std::move(work), done, this] {
                              try {
                                work();
                              } catch (const std::exception& error) {
                                std::cerr << "[naim-office] office work failed: " << error.what()
                                          << "\n";
                              }
                              done->store(true);
                              Wake();
                            }),
                            done});
}

void OfficeScheduler::JoinFinished() {
  for (auto it = workers_.begin(); it != workers_.end();) {
    if (it->done->load()) {
      it->thread.join();
      it = workers_.erase(it);
    } else {
      ++it;
    }
  }
}

void OfficeScheduler::InterpretProfile(const nlohmann::json& job) {
  const auto slot = job.at("slot").get<int>();
  const auto text = job.at("text").get<std::string>();
  try {
    store_.SetProfile(slot, text,
                      profiler_.Interpret(job.at("role").get<std::string>(), text, slot));
  } catch (const std::exception& error) {
    std::cerr << "[naim-office] agent profile " << slot << " failed: " << error.what() << "\n";
    store_.FailProfile(slot, text, error.what(), OfficeAgentProfiler::kMaxAttempts,
                       OfficeAgentProfiler::kRetryMs);
  }
}

void OfficeScheduler::WriteCard(const nlohmann::json& job) {
  const auto goal_id = job.at("id").get<std::string>();
  try {
    store_.SetCard(goal_id, card_writer_.Write(job));
  } catch (const std::exception& error) {
    std::cerr << "[naim-office] card of " << goal_id << " failed: " << error.what() << "\n";
    store_.FailCard(goal_id, error.what(), OfficeGoalCard::kMaxAttempts, OfficeGoalCard::kRetryMs);
  }
}

void OfficeScheduler::Tick() {
  JoinFinished();
  const auto now = std::chrono::steady_clock::now();
  if (now - last_reap_ >= kReapInterval) {
    last_reap_ = now;
    store_.ReapExpiredLeases();
    store_.ExpireActions(std::chrono::duration_cast<std::chrono::milliseconds>(kActionTimeout)
                             .count());
    if (config_.limits.goal_max_age_seconds > 0) {
      store_.CancelOldGoals(config_.limits.goal_max_age_seconds * 1000LL);
    }
    if (config_.limits.approval_ttl_seconds > 0) {
      store_.ExpireApprovals(config_.limits.approval_ttl_seconds * 1000LL);
    }
    if (config_.limits.question_ttl_seconds > 0) {
      store_.ExpireQuestions(config_.limits.question_ttl_seconds * 1000LL);
    }
    reflection_.Tick();
  }
  if (now - last_prune_ >= kPruneInterval) {
    last_prune_ = now;
    store_.PruneEndedGoals(OfficeStore::kEndedGoalKeepMs, OfficeStore::kPruneBatch);
  }
  store_.RefreshTasks();
  store_.ReconcileAgents();
  if (!profile_busy_.load()) {
    if (auto job = store_.NextProfileJob()) {
      profile_busy_ = true;
      Launch([this, job = std::move(*job)] {
        try {
          InterpretProfile(job);
        } catch (...) {
          profile_busy_ = false;
          throw;
        }
        profile_busy_ = false;
      });
    }
  }
  if (!card_busy_.load()) {
    if (auto job = store_.NextCardJob(OfficeGoalCard::kMaxAgeMs)) {
      card_busy_ = true;
      Launch([this, job = std::move(*job)] {
        try {
          WriteCard(job);
        } catch (...) {
          card_busy_ = false;
          throw;
        }
        card_busy_ = false;
      });
    }
  }
  if (!reflection_busy_.load()) {
    if (auto action = store_.NextOfficeAction()) {
      reflection_busy_ = true;
      Launch([this, action = std::move(*action)] {
        try {
          reflection_executor_.Run(action);
        } catch (...) {
          reflection_busy_ = false;
          throw;
        }
        reflection_busy_ = false;
      });
    }
  }
  if (!orchestrator_busy_.load()) {
    if (auto job = store_.NextOrchestratorJob()) {
      orchestrator_busy_ = true;
      Launch([this, job = std::move(*job)] {
        try {
          orchestrator_.Run(job);
        } catch (...) {
          orchestrator_busy_ = false;
          throw;
        }
        orchestrator_busy_ = false;
      });
    }
  }
  // A leased application task takes a worker place too: its application runs
  // the model call. The office API can change the number of worker places.
  const auto limits = config_.limits.WithOverrides(store_.LimitOverrides());
  while (ActiveWorkers() < limits.max_active_workers) {
    auto lease = store_.LeaseNextTask(config_.limits.max_agents, config_.limits.lease_seconds);
    if (!lease) {
      break;
    }
    if (lease->task.value("kind", std::string("goal")) == "app") {
      continue;
    }
    ++active_workers_;
    Launch([this, lease = std::move(*lease)] {
      try {
        runner_.Run(lease);
      } catch (...) {
        --active_workers_;
        throw;
      }
      --active_workers_;
    });
  }
}

}  // namespace naim::office
