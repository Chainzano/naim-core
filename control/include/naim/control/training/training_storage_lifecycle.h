#pragma once
#include "naim/control/settings/control_settings.h"
#include "naim/state/sqlite_store.h"
#include <functional>
#include <nlohmann/json.hpp>
#include <set>

namespace naim::controller {
std::uint64_t TrainingStorageReservation(const nlohmann::json &config,
                                         std::set<std::string> &present);
nlohmann::json TrainingStorageNodes(ControllerStore &store);
nlohmann::json TrainingStoragePolicy(ControllerStore &store,
                                     const std::string &node);
void QueueTrainingCacheTrim(ControllerStore &store, const std::string &node,
                            std::uint64_t target_free_bytes,
                            const nlohmann::json &keep_versions,
                            const nlohmann::json &cache,
                            const TrainingSettings &settings);
void ValidateTrainingStoragePolicy(const nlohmann::json &policy);
class TrainingStorageLifecycle {
public:
  TrainingStorageLifecycle(ControllerStore &store, TrainingSettings settings)
      : store_(store), settings_(settings) {}
  nlohmann::json Preview(const nlohmann::json &run, int owner,
                         const std::string &key);
  // Only an explicit request can retry connection failures.
  nlohmann::json Execute(const std::string &run, const std::string &plan,
                         int owner, const std::string &key,
                         bool explicit_request = false);
  nlohmann::json Cancel(const std::string &run, const std::string &plan,
                        int owner, const std::string &key);
  nlohmann::json Status(const std::string &run, const std::string &plan,
                        int owner, const std::string &key);
  void Pump(const std::string &lease, const std::function<void()> &renew = {});

  // Read-only. Explains each kept workspace and its operator choice.
  nlohmann::json Retention(const nlohmann::json &run);
  // Adds exact reasons to a response. Saved plans must not change, because
  // automatic cleanup can start a plan with a new id.
  nlohmann::json Describe(const nlohmann::json &run, nlohmann::json plan);
  // Queues a metadata check. It does not change the workspace.
  nlohmann::json Inspect(const nlohmann::json &run, const std::string &job);
  // Releases one workspace after an operator approves its exact file list.
  nlohmann::json ReleaseApproved(const nlohmann::json &run,
                                 const nlohmann::json &approval, int owner);

private:
  nlohmann::json OperatorChoice(const nlohmann::json &run,
                                const std::string &job);
  ControllerStore &store_;
  TrainingSettings settings_;
  std::function<void()> renew_;
};
} // namespace naim::controller
