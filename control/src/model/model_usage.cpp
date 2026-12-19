#include "naim/control/model/model_usage.h"

#include <algorithm>
#include <set>

#include "naim/control/model/model_library_paths.h"

namespace naim::controller {

ModelUsage::ModelUsage(const naim::ControllerStore& store) : store_(store) {}

std::map<std::string, std::vector<std::string>> ModelUsage::PlanesByPath() const {
  std::map<std::string, std::vector<std::string>> planes;
  const auto add = [&](const std::string& path, const std::string& user) {
    if (ModelLibraryPaths::IsUsable(path)) {
      planes[ModelLibraryPaths::Normalize(path)].push_back(user);
    }
  };
  for (const auto& state : store_.LoadDesiredStates()) {
    if (state.bootstrap_model && state.bootstrap_model->local_path) {
      add(*state.bootstrap_model->local_path, state.plane_name);
    }
    for (const auto& instance : state.instances) {
      for (const auto& mount : instance.app_model_mounts) {
        const auto user = state.plane_name + ":" + instance.name;
        add(mount.source_path, user);
        for (const auto& source_path : mount.source_paths) {
          add(source_path, user);
        }
      }
    }
  }
  return planes;
}

std::vector<std::string> ModelUsage::Planes(const std::vector<std::string>& paths) const {
  std::set<std::string> users;
  for (const auto& [used, planes] : PlanesByPath()) {
    if (std::ranges::any_of(paths, [&](const std::string& path) {
          return ModelLibraryPaths::IsWithin(used, path);
        })) {
      users.insert(planes.begin(), planes.end());
    }
  }
  return {users.begin(), users.end()};
}

std::optional<std::string> ModelUsage::TrainingJob(
    const std::vector<std::string>& paths) const {
  for (const auto& job : store_.LoadModelTrainingJobs()) {
    if (job.status != "queued" && job.status != "running" && job.status != "stopping") {
      continue;
    }
    if (Names(job.base_model_path, paths) ||
        Names(nlohmann::json::parse(job.training_config_json), paths)) {
      return job.id;
    }
  }
  return std::nullopt;
}

bool ModelUsage::Names(const nlohmann::json& value, const std::vector<std::string>& paths,
                       int depth) {
  if (depth > 32) {
    return true;
  }
  if (value.is_string()) {
    const auto text = value.get<std::string>();
    return text.starts_with("/") && std::ranges::any_of(paths, [&](const std::string& path) {
             return ModelLibraryPaths::IsWithin(text, path);
           });
  }
  return value.is_structured() && std::ranges::any_of(value, [&](const nlohmann::json& child) {
           return Names(child, paths, depth + 1);
         });
}

}  // namespace naim::controller
