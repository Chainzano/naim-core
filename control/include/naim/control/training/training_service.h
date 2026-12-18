#pragma once

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_request_support.h"
#include "naim/control/infra/service_result.h"
#include "naim/control/training/training_caller.h"
#include "naim/control/training/training_progress_store.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

class TrainingControllerChecks;

class TrainingService final {
 public:
  explicit TrainingService(const ControllerRequestSupport& request_support);

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const std::string& artifacts_root,
      const HttpRequest& request) const;

  void PumpWorkflows(const std::string& db_path, const std::string& artifacts_root) const;

  // The lock of the Training state. Each Training operation holds it.
  static std::recursive_mutex& Mutex();

  // The Training job and dataset operations. Each operation checks the access
  // of the caller (TrainingAccess): a read needs read access, a change needs a
  // Training change.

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
  // same way as the job operations. They do not check the owner of the run.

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

  std::optional<HttpResponse> HandleWorkflow(const std::string& db_path,
      const std::string& artifacts_root, const HttpRequest& request) const;
  HttpResponse BuildJson(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers = {}) const;
  nlohmann::json BuildJobPayload(const naim::ModelTrainingJobRecord& job,
                                  bool summary = false) const;
  nlohmann::json BuildRunPayload(ControllerStore &store,
                                 const ModelTrainingRunRecord &run,
                                 bool summary = false) const;
  nlohmann::json WorkflowResources(ControllerStore &store) const;
  static ServiceResult Result(ServiceOutcome outcome, nlohmann::json payload);
  // Saves a changed run and returns its state.
  ServiceResult SaveRun(ControllerStore& store,
                        ModelTrainingRunRecord& record,
                        nlohmann::json& run) const;
  const ControllerRequestSupport& request_support_;
};

}  // namespace naim::controller
