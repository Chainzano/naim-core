#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

// The rules for one executor profile: the local policy that connects an
// operation of a task to a runtime or a Training workflow of this Controller.
// It has resource locations, so a peer never gets it.
class ExecutorProfile final {
 public:
  // Returns the profile. Throws TaskDelegationError "invalid_profile" or a JSON
  // exception.
  static nlohmann::json Checked(const nlohmann::json& profile);
  static bool IsTrainingWorkflow(const nlohmann::json& profile);
  // A peer gets this value in place of the profile.
  static std::string Digest(const nlohmann::json& profile);
  // The request of the profile with the input of the task. Throws
  // TaskDelegationError "invalid_input" or std::invalid_argument.
  static nlohmann::json BuildRequest(const nlohmann::json& profile, const nlohmann::json& task);

 private:
  static void CheckContract(const nlohmann::json& profile);
  static void CheckResources(const nlohmann::json& profile);
  static void CheckRuntime(const nlohmann::json& profile);
  static void CheckTrainingWorkflow(const nlohmann::json& profile);
  static void CheckGraphBinding(const std::string& pointer);
  static void CheckPreparation(const nlohmann::json& profile);
  static void CheckLocalReferences(const nlohmann::json& schema);
  static std::string Driver(const nlohmann::json& profile);
  [[noreturn]] static void Refuse(const std::string& message);
};

}  // namespace naim::controller
