#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/http/controller_http_types.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Decides if the caller of a request can change a Training run or job. The
// owner and an administrator can change it. Records without a user owner belong
// to the installation: only an administrator or a key without a user owner can
// change them.
class TrainingOwnership final {
 public:
  TrainingOwnership(ControllerStore& store, const HttpRequest& request);

  // True when the request changes a run or a job. Other requests do not need
  // the owner check.
  static bool Covers(const HttpRequest& request);
  // Returns an HTTP status and a message when the caller cannot make the change
  // of a covered request.
  struct Refusal {
    int status_code;
    std::string message;
  };
  std::optional<Refusal> RefuseChange() const;

  // True: a signed-in administrator or Training operator, or an access key with
  // the training:write scope.
  bool CanChangeTraining() const;
  // True: the caller is signed in and controls the run.
  bool CanControlRun(const nlohmann::json& run) const;
  // The user that gets the ownership of new records. Zero: the installation.
  int CallerUserId() const;

  static int RunOwner(const nlohmann::json& run);
  static std::optional<ModelTrainingRunRecord> OwningRun(
      ControllerStore& store, const std::string& job_id,
      std::string* block_id = nullptr);

 private:
  bool Authenticated() const;
  bool OwnsUserRecord(int owner_user_id) const;
  bool AllowsRun(const nlohmann::json& run) const;
  bool AllowsJob(const std::string& job_id) const;
  // The job ID as the request handlers read it: without outer white space.
  static std::string JobId(const nlohmann::json& value);
  bool AllowsStageJobs(const nlohmann::json& body) const;
  bool AllowsTarget(const std::string& target) const;

  ControllerStore& store_;
  const HttpRequest& request_;
  std::optional<UserRecord> caller_;
};

}  // namespace naim::controller
