#pragma once
#include "naim/state/sqlite_store.h"
#include <nlohmann/json.hpp>

namespace naim::controller {
nlohmann::json TrainingStorageNodes(ControllerStore &store);
nlohmann::json TrainingStoragePolicy(ControllerStore &store,
                                     const std::string &node);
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
  void Pump(const std::string &lease);

private:
  ControllerStore &store_;
};
} // namespace naim::controller
