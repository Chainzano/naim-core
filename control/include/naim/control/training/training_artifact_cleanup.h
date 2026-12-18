#pragma once
#include "naim/state/sqlite_store.h"
#include <memory>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
namespace naim::controller {
class TrainingArtifactCleanup {
public:
  explicit TrainingArtifactCleanup(ControllerStore &store);
  nlohmann::json Plan(const nlohmann::json &run, const std::string &keep_sha,
                      int actor_user_id, const std::string &key_id = "",
                      bool persist = true,
                      const std::string &retirement_id = "",
                      const std::string &purge_sha = "");
  nlohmann::json Enqueue(const std::string &plan_id, int actor_user_id,
                         const std::string &key_id = "");
  nlohmann::json ReadOwned(const std::string &plan_id,
                           const std::string &run_id, int actor_user_id,
                           const std::string &key_id);
  nlohmann::json Cancel(const std::string &plan_id);
  nlohmann::json Inspect(const std::string &plan_id);
  void ReconcileKeyAccess();

private:
  ControllerStore &store_;
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_{nullptr,
                                                         sqlite3_close};
  void Authorize(const nlohmann::json &run, int actor, const std::string &key,
                 bool purge = false);
};
} // namespace naim::controller
