#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/service_result.h"
#include "naim/control/training/training_caller.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Decides if a caller can change a Training run or job. The owner, an
// administrator and a component of the controller can change it. Records without a user owner belong
// to the installation: only an administrator or a key without a user owner can
// change them.
class TrainingOwnership final {
 public:
  TrainingOwnership(ControllerStore& store, const TrainingCaller& caller);

  // The Forbidden result when the caller cannot make the change, else nothing.
  std::optional<ServiceResult> RefuseRun(const nlohmann::json& run) const;
  std::optional<ServiceResult> RefuseJob(const std::string& job_id) const;
  // The body of a new run or of a stage update can name jobs.
  std::optional<ServiceResult> RefuseStageJobs(const nlohmann::json& body) const;
  // A new job can belong to a planned stage of a run. Body field id.
  std::optional<ServiceResult> RefuseNewJob(const nlohmann::json& body) const;

  // True: a signed-in administrator or Training operator, or an access key with
  // the training:write scope.
  bool CanChangeTraining() const;
  // True: the caller has an identity and controls the run.
  bool CanControlRun(const nlohmann::json& run) const;
  // The user that gets the ownership of new records. Zero: the installation.
  int CallerUserId() const;

  static int RunOwner(const nlohmann::json& run);
  static std::optional<ModelTrainingRunRecord> OwningRun(
      ControllerStore& store, const std::string& job_id,
      std::string* block_id = nullptr);

 private:
  bool OwnsUserRecord(int owner_user_id) const;
  bool AllowsJob(const std::string& job_id) const;
  // The job ID as the request handlers read it: without outer white space.
  static std::string JobId(const nlohmann::json& value);
  bool AllowsStageJobs(const nlohmann::json& body) const;
  static ServiceResult RunRefusal();
  static ServiceResult JobRefusal();

  ControllerStore& store_;
  bool component_;
  std::string mcp_key_id_;
  std::optional<UserRecord> caller_;
};

}  // namespace naim::controller
