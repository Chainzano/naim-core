#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/control/infra/service_result.h"
#include "naim/control/settings/control_settings.h"
#include "naim/control/training/training_access.h"
#include "naim/control/training/training_caller.h"
#include "naim/control/training/training_progress_store.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

class TrainingControllerChecks;

class TrainingService final {
 public:
  TrainingService(const ControllerRequestSupport& request_support, TrainingSettings settings);

  void PumpWorkflows(const std::string& db_path, const std::string& artifacts_root) const;

  // The lock of the Training state. Each Training operation holds it.
  static std::recursive_mutex& Mutex();

  // The Training job and dataset operations. Each operation checks the access
  // of the caller (TrainingAccess): a read needs read access, a change needs a
  // Training change. A change of a job also needs its owner or an administrator
  // (TrainingOwnership).

  // training.presets
  ServiceResult ListPresets(const TrainingCaller& caller, const std::string& db_path) const;
  // training.preflight
  ServiceResult PreflightJob(const TrainingCaller& caller,
                             const std::string& db_path,
                             const std::string& artifacts_root,
                             const nlohmann::json& body) const;
  // training.dataset.inspect
  ServiceResult InspectDataset(const TrainingCaller& caller,
                               const std::string& db_path,
                               const std::string& artifacts_root,
                               const nlohmann::json& body) const;
  // training.dataset.inspection: the state of a node dataset inspection.
  ServiceResult ReadInspection(const TrainingCaller& caller,
                               const std::string& db_path,
                               const std::string& inspection_id) const;
  // training.dataset.prepare
  ServiceResult PrepareDatasetRequest(const TrainingCaller& caller,
                                      const std::string& db_path,
                                      const std::string& artifacts_root,
                                      const nlohmann::json& body) const;
  // training.job.create
  ServiceResult CreateJob(
      const TrainingCaller& caller,
      const std::string& db_path,
      const std::string& artifacts_root,
      const nlohmann::json& body,
      naim::HostAssignmentStatus initial_status = naim::HostAssignmentStatus::Pending) const;
  // training.jobs: query fields status and view.
  ServiceResult ListJobs(const TrainingCaller& caller,
                         const std::string& db_path,
                         const std::map<std::string, std::string>& query) const;
  // training.job.read
  ServiceResult GetJob(const TrainingCaller& caller,
                       const std::string& db_path,
                       const std::string& job_id,
                       bool include_progress = true) const;
  // training.job.stop (status "stopping") and training.job.resume (status
  // "queued"). A request caller may not change a controller check job.
  ServiceResult UpdateJobStatus(const TrainingCaller& caller,
                                const std::string& db_path,
                                const std::string& job_id,
                                const std::string& status,
                                const std::string& phase) const;
  // training.job.hide
  ServiceResult HideJob(const TrainingCaller& caller,
                        const std::string& db_path,
                        const std::string& job_id) const;
  // training.job.delete
  ServiceResult DeleteJob(const TrainingCaller& caller,
                          const std::string& db_path,
                          const std::string& job_id) const;
  // training.metrics, training.logs and training.events (kind metric, log or
  // event): query fields after, limit and mode.
  ServiceResult ReadProgress(const TrainingCaller& caller,
                             const std::string& db_path,
                             const std::string& job_id,
                             const std::string& kind,
                             const std::map<std::string, std::string>& query) const;

  // The Training run operations. They check the access of the caller in the
  // same way as the job operations. A change also needs the owner of the run or
  // an administrator (TrainingOwnership).

  // training.runs: query field view. The list includes the independent jobs.
  ServiceResult ListRuns(const TrainingCaller& caller,
                         const std::string& db_path,
                         const std::map<std::string, std::string>& query) const;
  // training.run.create
  ServiceResult CreateRun(const TrainingCaller& caller,
                          const std::string& db_path,
                          const nlohmann::json& body) const;
  // training.run.read
  ServiceResult ReadRun(const TrainingCaller& caller,
                        const std::string& db_path,
                        const std::string& id) const;
  // Ok when the caller has the access that the request needs and the run exists.
  // The HTTP handlers use it before they refuse a request that is not valid.
  ServiceResult FindRun(const TrainingCaller& caller,
                        const std::string& db_path,
                        TrainingAccess::Need need,
                        const std::string& id) const;
  // training.run.rename: body field output_name.
  ServiceResult RenameRun(const TrainingCaller& caller,
                          const std::string& db_path,
                          const std::string& id,
                          const nlohmann::json& body) const;
  // training.run.stage.update: body fields job_id, status and result.
  ServiceResult UpdateRunStage(const TrainingCaller& caller,
                               const std::string& db_path,
                               const std::string& id,
                               const std::string& key,
                               const nlohmann::json& body) const;
  // training.stop, training.resume, training.run.hide and training.run.fail
  // (action stop, resume, hide or fail). Only fail reads the body: message.
  ServiceResult ControlRun(const TrainingCaller& caller,
                           const std::string& db_path,
                           const std::string& id,
                           const std::string& action,
                           const nlohmann::json& body) const;

  // The Training workflow operations. They check the access of the caller in
  // the same way as the job operations. A change of a run also needs its owner
  // or an administrator (TrainingOwnership). The owner of a draft is not checked.

  // training.runtime.read and training.runtime.update: the image of new runs. An
  // update needs an administrator. Body field image.
  ServiceResult ReadRuntime(const AuthCredentials& caller, const std::string& db_path) const;
  ServiceResult UpdateRuntime(const AuthCredentials& caller,
                              const std::string& db_path,
                              const nlohmann::json& profile) const;
  // training.artifacts
  ServiceResult ListArtifacts(const AuthCredentials& caller, const std::string& db_path) const;
  // training.executors
  ServiceResult ListExecutors(const AuthCredentials& caller, const std::string& db_path) const;
  // training.executor.register: needs an administrator. The ID must match the ID
  // of the executor manifest.
  ServiceResult RegisterExecutor(const AuthCredentials& caller,
                                 const std::string& db_path,
                                 const std::string& id,
                                 const nlohmann::json& executor) const;
  // training.plans
  ServiceResult ListPlans(const AuthCredentials& caller, const std::string& db_path) const;
  // training.plan.create: makes a draft from a registered plan generator.
  ServiceResult CreatePlanDraft(const AuthCredentials& caller,
                                const std::string& db_path,
                                const std::string& type,
                                const nlohmann::json& input) const;
  // training.blocks
  ServiceResult ListBlocks(const AuthCredentials& caller, const std::string& db_path) const;
  // training.resources
  ServiceResult ListResources(const AuthCredentials& caller, const std::string& db_path) const;
  // training.drafts
  ServiceResult ListDrafts(const AuthCredentials& caller, const std::string& db_path) const;
  // training.draft.create
  ServiceResult CreateDraft(const AuthCredentials& caller,
                            const std::string& db_path,
                            const nlohmann::json& input) const;
  // training.draft.read
  ServiceResult ReadDraft(const AuthCredentials& caller,
                          const std::string& db_path,
                          const std::string& id) const;
  // The same check as FindRun, for a draft.
  ServiceResult FindDraft(const AuthCredentials& caller,
                          const std::string& db_path,
                          TrainingAccess::Need need,
                          const std::string& id) const;
  // training.draft.estimate
  ServiceResult EstimateDraft(const AuthCredentials& caller,
                              const std::string& db_path,
                              const std::string& id) const;
  // training.draft.update: body field revision is necessary.
  ServiceResult UpdateDraft(const AuthCredentials& caller,
                            const std::string& db_path,
                            const std::string& id,
                            const nlohmann::json& input) const;
  // training.validate and training.start: body field revision. A start with an
  // experiment budget needs the owner or the creator of the budget, or an
  // administrator.
  ServiceResult ValidateDraft(const AuthCredentials& caller,
                              const std::string& db_path,
                              const std::string& id,
                              const nlohmann::json& input) const;
  ServiceResult StartDraft(const AuthCredentials& caller,
                           const std::string& db_path,
                           const std::string& id,
                           const nlohmann::json& input) const;
  // training.runs.compare: body field run_ids.
  ServiceResult CompareRuns(const AuthCredentials& caller,
                            const std::string& db_path,
                            const nlohmann::json& input) const;
  // training.run.notifications.read and training.run.notifications.update
  ServiceResult ReadRunNotifications(const AuthCredentials& caller,
                                     const std::string& db_path,
                                     const std::string& id) const;
  ServiceResult UpdateRunNotifications(const AuthCredentials& caller,
                                       const std::string& db_path,
                                       const std::string& id,
                                       const nlohmann::json& input) const;
  // training.run.snapshot and training.results
  ServiceResult ReadRunSnapshot(const AuthCredentials& caller,
                                const std::string& db_path,
                                const std::string& id) const;
  ServiceResult ReadRunResults(const AuthCredentials& caller,
                               const std::string& db_path,
                               const std::string& id) const;
  // training.recover: recovers the graph action with the key.
  ServiceResult RecoverBlock(const AuthCredentials& caller,
                             const std::string& db_path,
                             const std::string& id,
                             const std::string& key,
                             const nlohmann::json& recovery) const;

  // The Conflict result when a request caller changes a controller check job
  // (an ID that starts with "rc-"), else nothing.
  static std::optional<ServiceResult> RejectControllerCheckChange(const std::string& job_id);

  // The message of a failed operation for an internal caller. It writes the
  // text of an internal error to the log and returns a general message, because
  // the caller can show the message to a user or to a peer controller.
  static std::string FailureMessage(const ServiceResult& result, const std::string& fallback);

 private:
  friend class TrainingControllerChecks;
  static int EnsureHeldControllerCheck(ControllerStore &store,
                                      const ModelTrainingJobRecord &job,
                                      const std::string &artifacts_root);

  static void EnsureWorkflowAssignment(ControllerStore &store,
                                       const ModelTrainingJobRecord &job,
                                       const std::string &artifacts_root);
  nlohmann::json BuildJobPayload(const naim::ModelTrainingJobRecord& job,
                                  bool summary = false) const;
  nlohmann::json BuildRunPayload(ControllerStore &store,
                                 const ModelTrainingRunRecord &run,
                                 bool summary = false) const;
  nlohmann::json WorkflowResources(ControllerStore &store) const;
  static ServiceResult Result(ServiceOutcome outcome, nlohmann::json payload);
  // Checks the access, then runs a workflow operation under the Training lock. A
  // conflict gives Conflict, another exception gives Unprocessable.
  ServiceResult WorkflowOperation(
      const AuthCredentials& caller,
      const std::string& db_path,
      TrainingAccess::Need need,
      const std::function<ServiceResult(ControllerStore&)>& operation) const;
  // Validates the draft. With start, it also starts a run of a valid draft.
  ServiceResult CheckDraft(const AuthCredentials& caller,
                           const std::string& db_path,
                           const std::string& id,
                           const nlohmann::json& input,
                           bool start) const;
  // The run with its jobs and recovery options, and optionally its results.
  ServiceResult DescribeRun(const AuthCredentials& caller,
                            const std::string& db_path,
                            const std::string& id,
                            bool with_results) const;
  // Saves a changed run and returns its state.
  ServiceResult SaveRun(ControllerStore& store,
                        ModelTrainingRunRecord& record,
                        nlohmann::json& run) const;
  const ControllerRequestSupport& request_support_;
  TrainingSettings settings_;
};

}  // namespace naim::controller
