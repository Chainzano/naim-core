#include "naim/control/training/training_storage_service.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <utility>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/training/training_access.h"
#include "naim/control/training/training_service.h"
#include "naim/control/training/training_storage_lifecycle.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using Json = nlohmann::json;

TrainingStorageService::TrainingStorageService(std::string db_path)
    : db_path_(std::move(db_path)) {}

ServiceResult TrainingStorageService::ReadPolicy(const AuthCredentials& caller,
                                                 const std::string& node_name) const {
  std::lock_guard<std::recursive_mutex> lock(TrainingService::Mutex());
  ControllerStore store(db_path_);
  const auto principal = AuthSupportService().AuthenticateControllerUserSession(store, caller);
  if (!principal || principal->first.role != "admin") {
    return ServiceResult{ServiceOutcome::Forbidden,
                         {{"message", "Administrator access is required."}}};
  }
  if (!store.LoadRegisteredHost(node_name)) {
    return ServiceResult{ServiceOutcome::NotFound, {{"message", "Node not found."}}};
  }
  return ServiceResult{ServiceOutcome::Ok, {{"policy", TrainingStoragePolicy(store, node_name)}}};
}

ServiceResult TrainingStorageService::UpdatePolicy(const AuthCredentials& caller,
                                                   const std::string& node_name,
                                                   const Json& policy) const {
  std::lock_guard<std::recursive_mutex> lock(TrainingService::Mutex());
  auto checked = ReadPolicy(caller, node_name);
  if (checked.outcome != ServiceOutcome::Ok) {
    return checked;
  }
  try {
    ControllerStore store(db_path_);
    ValidateTrainingStoragePolicy(policy);
    store.UpsertControllerSetting("training.storage.policy." + node_name, policy.dump());
    if (policy.value("automatic_cleanup", true) == false) {
      for (const auto& assignment :
           store.LoadHostAssignments(node_name, std::nullopt, "training-cache-trim:" + node_name)) {
        if (assignment.status == HostAssignmentStatus::Pending ||
            assignment.status == HostAssignmentStatus::Claimed ||
            assignment.status == HostAssignmentStatus::Held) {
          store.UpdateHostAssignmentStatus(assignment.id, HostAssignmentStatus::Failed,
                                           "Automatic cache cleanup was disabled.");
        }
      }
    }
    return ServiceResult{ServiceOutcome::Ok,
                         {{"policy", TrainingStoragePolicy(store, node_name)}}};
  } catch (const std::exception& error) {
    return ServiceResult{ServiceOutcome::Unprocessable, {{"message", error.what()}}};
  }
}

ServiceResult TrainingStorageService::Browse(const AuthCredentials& caller,
                                             const Json& body) const {
  std::lock_guard<std::recursive_mutex> lock(TrainingService::Mutex());
  try {
    ControllerStore store(db_path_);
    if (auto denied =
            TrainingAccess::Check(store, caller, TrainingAccess::Need::TrainingChange)) {
      return *denied;
    }
    const auto node = body.at("node_name").get<std::string>();
    const auto hosts = store.LoadRegisteredHosts();
    const auto host = std::find_if(hosts.begin(), hosts.end(),
                                   [&](const auto& item) { return item.node_name == node; });
    if (host == hosts.end() || host->registration_state != "registered" ||
        (!host->storage_role_enabled && host->derived_role != "storage")) {
      throw std::invalid_argument("Choose a registered storage node.");
    }
    if (host->session_state != "connected") {
      return ServiceResult{ServiceOutcome::Conflict, {{"message", "The storage node is offline."}}};
    }
    if (Json::parse(host->capabilities_json)
            .value("runtime_capabilities", Json::object())
            .value("training_storage_browser", 0) < 1) {
      return ServiceResult{
          ServiceOutcome::Conflict,
          {{"message", "Update this node's worker to browse Training source files."}}};
    }
    const std::filesystem::path relative(body.value("relative_path", std::string{}));
    if (relative.is_absolute() || relative.string().size() > 4096) {
      throw std::invalid_argument("Choose a relative storage location.");
    }
    for (const auto& part : relative) {
      if (part == ".." || (part != "." && part.string().starts_with('.'))) {
        throw std::invalid_argument("Choose a visible location inside storage.");
      }
    }
    const auto cursor = body.value("cursor", std::string{});
    if (cursor.size() > 1024) {
      throw std::invalid_argument("The directory cursor is too long.");
    }
    HostAssignment assignment;
    assignment.node_name = node;
    assignment.assignment_type = "training-storage-list";
    assignment.plane_name =
        "training-storage:" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    assignment.desired_generation = 1;
    assignment.desired_state_json =
        Json{{"relative_path", relative.generic_string()}, {"cursor", cursor}}.dump();
    store.EnqueueHostAssignments({assignment}, "browse training storage");
    const auto saved = store.LoadHostAssignments(node, std::nullopt, assignment.plane_name);
    return ServiceResult{ServiceOutcome::Accepted,
                         {{"assignment_id", saved.back().id}, {"status", "pending"}}};
  } catch (const std::exception& error) {
    return ServiceResult{ServiceOutcome::Unprocessable, {{"message", error.what()}}};
  }
}

ServiceResult TrainingStorageService::Listing(const AuthCredentials& caller,
                                              const std::string& listing_id) const {
  std::lock_guard<std::recursive_mutex> lock(TrainingService::Mutex());
  try {
    ControllerStore store(db_path_);
    if (auto denied = TrainingAccess::Check(store, caller, TrainingAccess::Need::Read)) {
      return *denied;
    }
    if (listing_id.empty() || listing_id.size() > 10 ||
        !std::all_of(listing_id.begin(), listing_id.end(),
                     [](unsigned char ch) { return std::isdigit(ch); })) {
      throw std::invalid_argument("Choose a valid storage listing.");
    }
    const auto assignment = store.LoadHostAssignment(std::stoi(listing_id));
    if (!assignment || assignment->assignment_type != "training-storage-list") {
      return ServiceResult{ServiceOutcome::NotFound, {{"message", "Storage listing not found."}}};
    }
    const auto progress = Json::parse(assignment->progress_json, nullptr, false);
    const auto report =
        progress.is_object() ? progress.value("report", Json::object()) : Json::object();
    return ServiceResult{ServiceOutcome::Ok,
                         {{"status", ToString(assignment->status)},
                          {"node_name", assignment->node_name},
                          {"message", assignment->status_message},
                          {"listing", report.value("listing", Json(nullptr))}}};
  } catch (const std::exception& error) {
    return ServiceResult{ServiceOutcome::Unprocessable, {{"message", error.what()}}};
  }
}

}  // namespace naim::controller
