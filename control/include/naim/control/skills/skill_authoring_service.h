#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"
#include "naim/control/skills/plane_tools_service.h"

namespace naim::controller {

// Skill creation by the model: the rules for the system prompt, the
// ownership rule, and the background jobs with their worker.

inline constexpr int kMaxOpenSkillAuthoringJobsPerOwner = 2;
inline constexpr int kMaxOpenSkillAuthoringJobsPerPlane = 20;
// The time limit of one background job.
inline constexpr int kSkillAuthoringJobSeconds = 600;
// The bytes of the last model text that a job result keeps.
inline constexpr std::size_t kSkillAuthoringModelTextBytes = 1000;

// The rules of skill creation for the system prompt: short rules for a
// response, the full rules with the naim_skill API and the library list for
// a background job.
std::string SkillAuthoringInstruction(bool background);
// The rules of a response that creates skills only in background jobs.
// notice: a later answer of the conversation gets the job result.
std::string SkillAuthoringBackgroundOnlyInstruction(bool notice);

// Adds the package files (text) and the schemas of a version to a skill card.
void AddSkillPackage(naim::ControllerStore& store, const naim::SkillVersionRecord& version,
                     nlohmann::json* card);

// A model created the skill in this plane: the author of its first version
// has createdIn reply or background and names the plane. The controller writes
// these fields for a model; the operator SkillsFactory API can write them too.
bool IsModelSkillOfPlane(naim::ControllerStore& store, const std::string& skill_id,
                         const std::string& plane_name);

// Why the model may not change the skill (a new version): it is not a model
// skill of this plane, it is attached to another plane, or a
// skill that a model did not create in this plane extends it. Empty when the
// model may change it.
std::string ModelSkillChangeProblem(naim::ControllerStore& store, const std::string& skill_id,
                                    const std::string& plane_name);

// The effect policy of model-created skills when the stored desired state of
// the plane lets the model create skills now; nullopt when it does not.
std::optional<std::vector<std::string>> CurrentAuthoringPolicy(naim::ControllerStore& store,
                                                               const std::string& plane_name);

// The user message of a background job: its task and the skill hints.
std::string SkillAuthoringJobTask(const naim::SkillAuthoringJobRecord& job);

// API JSON of a job.
nlohmann::json SkillAuthoringJobJson(const naim::SkillAuthoringJobRecord& job);
// The notice of a finished job in naim.skill_authoring.
nlohmann::json SkillAuthoringNotice(const naim::SkillAuthoringJobRecord& job);
// The system message line of a finished job for the next model request.
std::string SkillAuthoringNoticeLine(const naim::SkillAuthoringJobRecord& job);

// Cancels a queued or running job. Returns false when the job is finished.
bool CancelSkillAuthoringJob(naim::ControllerStore& store, const std::string& job_id);

// The notices (naim.skill_authoring) of the finished jobs of the owner and
// session that no response reported; adds their system lines to `lines`.
// Anonymous requests have none.
nlohmann::json LoadSkillAuthoringNotices(naim::ControllerStore& store,
                                         const std::string& plane_name,
                                         const std::string& owner_kind,
                                         const std::optional<int>& owner_user_id,
                                         const std::string& session_id, std::string* lines);
// Marks the jobs of the notices notified, after a response that carries them
// was built or sent.
void MarkSkillAuthoringNoticesDelivered(const std::string& db_path,
                                        const nlohmann::json& notices);

// Wakes the job workers of this process.
void NotifySkillAuthoringWorkers();

// The number of worker threads: NAIM_SKILL_AUTHORING_WORKERS (0 to 8),
// default 1.
int SkillAuthoringWorkerCount();

// Runs the model loop of one job with the creation state of the job.
// Throws when the job cannot run.
using SkillAuthoringJobRunner = std::function<void(
    const naim::SkillAuthoringJobRecord& job, const std::shared_ptr<SkillAuthoring>& authoring)>;

// Takes queued jobs and runs them. The final status: approved after an
// approved draft; rejected after 5 failed drafts, or when the model stopped
// after failed drafts; failed at the time limit, after a fault of the model
// loop or without a draft. A controller stop before a decision leaves the job
// running; a running job that stays unchanged longer than its time limit and
// a margin becomes failed (interrupted), at start and at each poll.
class SkillAuthoringWorker final {
 public:
  SkillAuthoringWorker(std::string db_path, SkillAuthoringJobRunner runner,
                       int threads = SkillAuthoringWorkerCount(),
                       int job_seconds = kSkillAuthoringJobSeconds);
  ~SkillAuthoringWorker();
  SkillAuthoringWorker(const SkillAuthoringWorker&) = delete;
  SkillAuthoringWorker& operator=(const SkillAuthoringWorker&) = delete;

  // Marks stale running jobs failed (interrupted) and starts the threads.
  void Start();
  void Stop();
  // Runs one queued job in the calling thread. Returns false when no job is
  // queued.
  bool RunOne();
  void SweepStaleJobs() const;

 private:
  std::string db_path_;
  SkillAuthoringJobRunner runner_;
  int threads_;
  int job_seconds_;
  std::atomic<bool> stopping_{false};
  std::vector<std::jthread> workers_;
};

}  // namespace naim::controller
