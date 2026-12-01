#pragma once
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
                            const nlohmann::json &cache);
void ValidateTrainingStoragePolicy(const nlohmann::json &policy);
class TrainingStorageLifecycle {
public:
  explicit TrainingStorageLifecycle(ControllerStore &store) : store_(store) {}
  nlohmann::json Preview(const nlohmann::json &run, int owner,
                         const std::string &key);
  nlohmann::json Execute(const std::string &run, const std::string &plan,
                         int owner, const std::string &key);
  nlohmann::json Cancel(const std::string &run, const std::string &plan,
                        int owner, const std::string &key);
  nlohmann::json Status(const std::string &run, const std::string &plan,
                        int owner, const std::string &key);
  void Pump(const std::string &lease, const std::function<void()> &renew = {});

private:
  ControllerStore &store_;
  std::function<void()> renew_;
};
} // namespace naim::controller
