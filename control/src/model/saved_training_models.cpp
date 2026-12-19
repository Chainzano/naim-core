#include "naim/control/model/saved_training_models.h"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <set>
#include <system_error>

#include "naim/control/model/model_library_paths.h"
#include "naim/control/training/training_artifacts.h"

namespace naim::controller {

using nlohmann::json;

SavedTrainingModels::SavedTrainingModels(naim::ControllerStore& store) {
  AddRuns(store);
  AddRetained(store);
  const auto results = copies_;
  std::set<std::string> deleted;
  for (const auto& artifact : TrainingArtifacts(store).List()) {
    const auto sha = artifact.at("sha256").get<std::string>();
    if (artifact.at("lifecycle") == "deleted") {
      deleted.insert(sha);
      continue;
    }
    const auto saved = std::ranges::find(results, sha, &SavedTrainingModel::sha256);
    if (saved == results.end()) {
      continue;
    }
    for (const auto& replica : artifact.at("replicas")) {
      const auto path = replica.value("path", std::string{});
      const auto state = replica.at("state").get<std::string>();
      const std::string cleanup = "cleanup-";
      if (!path.empty() && state != "released") {
        copies_.push_back({.sha256 = sha,
                           .name = saved->name,
                           .run_id = saved->run_id,
                           .path = path,
                           .recorded = true,
                           .cleanup_id = state.starts_with(cleanup)
                                             ? state.substr(cleanup.size())
                                             : std::string{}});
      }
    }
  }
  std::erase_if(copies_, [&](const auto& copy) { return deleted.contains(copy.sha256); });
}

std::optional<SavedTrainingModel> SavedTrainingModels::FindRecorded(
    const std::string& path) const {
  const auto copy = std::ranges::find_if(copies_, [&](const auto& saved) {
    return saved.recorded && !saved.run_id.empty() &&
           ModelLibraryPaths::IsWithin(saved.path, path) &&
           ModelLibraryPaths::IsWithin(path, saved.path);
  });
  return copy == copies_.end() ? std::nullopt : std::optional(*copy);
}

std::vector<SavedTrainingModel> SavedTrainingModels::CopiesOf(const std::string& sha256) const {
  std::vector<SavedTrainingModel> copies;
  std::ranges::copy_if(copies_, std::back_inserter(copies),
                       [&](const auto& saved) { return saved.sha256 == sha256; });
  return copies;
}

std::optional<SavedTrainingModel> SavedTrainingModels::FindOverlap(
    const std::vector<std::string>& paths) const {
  std::vector<std::string> wanted;
  for (const auto& path : paths) {
    std::ranges::copy(Forms(path), std::back_inserter(wanted));
  }
  const auto copy = std::ranges::find_if(copies_, [&](const auto& saved) {
    auto forms = Forms(saved.path);
    // The saved path can be a link to the files.
    std::error_code error;
    const auto files = std::filesystem::weakly_canonical(saved.path, error);
    if (!error) {
      forms.push_back(files.string());
    }
    return ModelLibraryPaths::Overlap(forms, wanted);
  });
  return copy == copies_.end() ? std::nullopt : std::optional(*copy);
}

void SavedTrainingModels::AddRuns(const naim::ControllerStore& store) {
  for (const auto& record : store.LoadModelTrainingRuns()) {
    const auto run = json::parse(record.payload_json);
    for (const auto& stage : run.value("stages", json::array())) {
      const auto result = stage.value("result", json::object());
      if (result.contains("library_run_id")) {
        AddResult(result, record.id);
      }
    }
  }
}

void SavedTrainingModels::AddRetained(const naim::ControllerStore& store) {
  if (const auto retained = store.LoadControllerSetting("model_library.retained_models")) {
    for (const auto& result : json::parse(*retained)) {
      AddResult(result, "");
    }
  }
}

void SavedTrainingModels::AddResult(const json& result, const std::string& run_id) {
  const auto sha = result.value("sha256", std::string{});
  const auto path = result.value("model_path", std::string{});
  if (!path.empty()) {
    copies_.push_back({.sha256 = sha,
                       .name = result.value("library_name", sha),
                       .run_id = run_id,
                       .path = path});
  }
}

std::vector<std::string> SavedTrainingModels::Forms(const std::string& path) {
  const std::filesystem::path name(path);
  std::error_code error;
  const auto folder = std::filesystem::weakly_canonical(name.parent_path(), error);
  if (error) {
    return {path};
  }
  return {path, (folder / name.filename()).string()};
}

}  // namespace naim::controller
