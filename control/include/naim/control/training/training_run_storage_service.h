#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/service_result.h"
#include "naim/control/settings/control_settings.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The local workspaces and the extra artifacts of one Training run. Only a
// signed-in administrator or the responsible operator of the run may use the
// operations. TrainingAccess applies: a read needs read access, a change needs a
// Training change. Another operator gets NotFound for a read and Forbidden for a
// change.
class TrainingRunStorageService final {
 public:
  static constexpr std::string_view kNodes = "training.storage.nodes";
  static constexpr std::string_view kRetention = "training.storage.retention";
  static constexpr std::string_view kInspect = "training.storage.inspect";
  static constexpr std::string_view kRelease = "training.storage.release";
  static constexpr std::string_view kPlan = "training.storage.plan";
  static constexpr std::string_view kExecute = "training.storage.execute";
  static constexpr std::string_view kCancel = "training.storage.cancel";
  static constexpr std::string_view kStatus = "training.storage.status";
  static constexpr std::string_view kCleanupPlan = "training.cleanup.plan";
  static constexpr std::string_view kCleanupExecute = "training.cleanup.execute";
  static constexpr std::string_view kCleanupStatus = "training.cleanup.status";

  TrainingRunStorageService(std::string db_path, TrainingSettings settings);

  // The error of a caller that cannot use the run, else nothing.
  std::optional<ServiceResult> CheckAccess(const AuthCredentials& caller,
                                           const std::string& run_id,
                                           bool change) const;

  // training.storage.nodes: an administrator also gets the stuck releases.
  ServiceResult Nodes(const AuthCredentials& caller, const std::string& run_id) const;
  // training.storage.retention
  ServiceResult Retention(const AuthCredentials& caller, const std::string& run_id) const;
  // training.storage.inspect: body field job_id. An MCP key is Forbidden.
  ServiceResult Inspect(const AuthCredentials& caller,
                        const std::string& run_id,
                        const nlohmann::json& body) const;
  // training.storage.release: the approval of the exact file list of one
  // workspace. An MCP key is Forbidden.
  ServiceResult Release(const AuthCredentials& caller,
                        const std::string& run_id,
                        const nlohmann::json& approval) const;
  // training.storage.plan
  ServiceResult Plan(const AuthCredentials& caller, const std::string& run_id) const;
  // training.storage.execute, cancel and status: body field plan_id.
  ServiceResult Execute(const AuthCredentials& caller,
                        const std::string& run_id,
                        const nlohmann::json& body) const;
  ServiceResult Cancel(const AuthCredentials& caller,
                       const std::string& run_id,
                       const nlohmann::json& body) const;
  ServiceResult Status(const AuthCredentials& caller,
                       const std::string& run_id,
                       const nlohmann::json& body) const;
  // training.cleanup.plan: body field keep_artifact_id.
  ServiceResult CleanupPlan(const AuthCredentials& caller,
                            const std::string& run_id,
                            const nlohmann::json& body) const;
  // training.cleanup.execute and status: body field plan_id.
  ServiceResult CleanupExecute(const AuthCredentials& caller,
                               const std::string& run_id,
                               const nlohmann::json& body) const;
  ServiceResult CleanupStatus(const AuthCredentials& caller,
                              const std::string& run_id,
                              const nlohmann::json& body) const;

 private:
  // The run and the identity of a caller that may use it.
  struct OwnedRun {
    nlohmann::json run;
    naim::UserRecord user;
    std::string key_id;
  };
  using Operation = std::function<ServiceResult(ControllerStore&, const OwnedRun&)>;

  // Checks the owner and the access, then runs the operation under the
  // Training lock. An exception gives Unprocessable.
  ServiceResult Run(const AuthCredentials& caller,
                    const std::string& run_id,
                    bool change,
                    const Operation& operation) const;
  static ServiceResult RejectKey();

  std::string db_path_;
  TrainingSettings settings_;
};

}  // namespace naim::controller
