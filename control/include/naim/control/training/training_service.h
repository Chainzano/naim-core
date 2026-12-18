#pragma once

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/http/controller_http_types.h"
#include "naim/http/controller_http_transport.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/state/sqlite_store.h"
#include "naim/control/training/training_progress_store.h"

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

 private:
  friend class TrainingControllerChecks;
  static std::recursive_mutex& Mutex();
  static int EnsureHeldControllerCheck(ControllerStore &store,
                                      const ModelTrainingJobRecord &job,
                                      const std::string &artifacts_root);

  std::optional<HttpResponse> HandleBudgets(const std::string &db_path,
                                           const HttpRequest &request) const;
  std::optional<HttpResponse>
  HandleCredentials(const std::string &db_path,
                    const HttpRequest &request) const;
  std::optional<HttpResponse> HandleUploads(const std::string& db_path,
                                            const HttpRequest& request) const;
  std::optional<HttpResponse> HandleStorage(const std::string &db_path,
                                            const HttpRequest &request) const;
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
  std::optional<HttpResponse> HandleRuns(const std::string &db_path,
                                         const HttpRequest &request) const;
  HttpResponse ListPresets() const;
  HttpResponse PreflightJob(
      const std::string& artifacts_root,
      const HttpRequest& request) const;
  HttpResponse InspectDataset(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse PrepareDatasetRequest(
      const std::string& artifacts_root,
      const HttpRequest& request) const;
  HttpResponse CreateJob(
      const std::string& db_path,
      const std::string& artifacts_root,
      const HttpRequest& request,
      naim::HostAssignmentStatus initial_status = naim::HostAssignmentStatus::Pending) const;
  HttpResponse ListJobs(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse GetJob(const std::string &db_path, const std::string &job_id,
                      bool include_progress = true) const;
  HttpResponse UpdateJobStatus(
      const std::string& db_path,
      const std::string& job_id,
      const std::string& status,
      const std::string& phase) const;
  HttpResponse HideJob(
      const std::string& db_path,
      const std::string& job_id) const;
  HttpResponse DeleteJob(
      const std::string& db_path,
      const std::string& job_id) const;
  HttpResponse ReadProgress(
      const std::string& db_path,
      const std::string& job_id,
      const std::string& kind,
      const HttpRequest& request) const;

  const ControllerRequestSupport& request_support_;
};

}  // namespace naim::controller
