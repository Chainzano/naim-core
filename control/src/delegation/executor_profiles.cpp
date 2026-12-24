#include "naim/control/delegation/executor_profiles.h"

#include <algorithm>
#include <iostream>
#include <map>
#include <set>
#include <utility>

#include "naim/control/delegation/executor_profile.h"
#include "naim/control/delegation/task_delegation.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr auto kSetting = "delegation.executor-profiles";
constexpr std::size_t kMaxProfiles = 32;
constexpr std::size_t kMaxBytes = 256 * 1024;

bool AllowsUser(const json& profile, int user_id) {
  return std::ranges::contains(profile.at("allowed_user_ids"), json(user_id));
}

ServiceResult Refused(const std::string& error) {
  return ServiceResult{ServiceOutcome::Unprocessable, json{{"error", error}}};
}

}  // namespace

ExecutorProfiles::ExecutorProfiles(std::string database) : database_(std::move(database)) {}

json ExecutorProfiles::Load(json* left_out) const {
  ControllerStore store(database_);
  const auto stored = store.LoadControllerSetting(kSetting);
  const auto loaded = stored ? json::parse(*stored) : json::array();
  if (!loaded.is_array() || loaded.size() > kMaxProfiles) {
    throw TaskDelegationError("invalid_profile", "Use a bounded executor profile list.");
  }
  auto valid = json::array();
  for (std::size_t index = 0; index < loaded.size(); ++index) {
    try {
      valid.push_back(ExecutorProfile::Checked(loaded.at(index)));
    } catch (const std::exception& error) {
      std::cerr << "[naim-controller] stored executor profile " << index
                << " is not valid and is not used: " << error.what() << "\n";
      if (left_out != nullptr) {
        left_out->push_back({{"index", index}, {"error", error.what()}});
      }
    }
  }
  return valid;
}

json ExecutorProfiles::Find(const json& capability) const {
  for (const auto& profile : Load()) {
    if (profile.at("runtime") == capability.at("runtime") &&
        profile.at("operation") == capability.at("operation") &&
        capability.at("profile_digest") == ExecutorProfile::Digest(profile)) {
      return profile;
    }
  }
  throw TaskDelegationError("executor_revoked", "The task executor profile was removed.");
}

bool ExecutorProfiles::Permits(int user_id, const json& task) const {
  for (const auto& profile : Load()) {
    if (profile.at("operation") == task.at("operation") &&
        AllowsUser(profile, user_id)) {
      (void)ExecutorProfile::BuildRequest(profile, task);
      return true;
    }
  }
  return false;
}

bool ExecutorProfiles::PermitsCapability(int user_id, const json& capability) const {
  try {
    return AllowsUser(Find(capability), user_id);
  } catch (const TaskDelegationError& error) {
    if (error.code() != "executor_revoked") {
      throw;
    }
    return false;
  }
}

ServiceResult ExecutorProfiles::Replace(const std::string& text) const {
  const auto profiles = json::parse(text);
  if (!profiles.is_array() || profiles.size() > kMaxProfiles || text.size() > kMaxBytes) {
    return Refused("bounded_executor_list_required");
  }
  std::set<std::pair<std::string, std::string>> distinct;
  std::map<std::string, json> resources;
  for (const auto& profile : profiles) {
    (void)ExecutorProfile::Checked(profile);
    if (!distinct.emplace(profile.at("runtime"), profile.at("operation")).second) {
      return Refused("duplicate_executor_profile");
    }
    const auto runtime = profile.at("runtime").get<std::string>();
    const json limits = {profile.at("slots"), profile.at("memory_bytes"), profile.at("backend"),
                         profile.at("platform")};
    if (resources.contains(runtime) && resources.at(runtime) != limits) {
      return Refused("shared_runtime_limits_must_match");
    }
    resources[runtime] = limits;
  }
  ControllerStore(database_).UpsertControllerSetting(kSetting, profiles.dump());
  return ServiceResult{ServiceOutcome::Ok, json{{"updated", true}}};
}

}  // namespace naim::controller
