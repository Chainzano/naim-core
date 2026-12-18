#include "naim/host/state_apply/hostd_model_library_delete.h"

#include <filesystem>
#include <stdexcept>
#include <vector>

namespace naim::hostd {
namespace {

namespace fs = std::filesystem;

bool IsStrictlyInside(const fs::path& path, const fs::path& root) {
  const auto relative = path.lexically_relative(root);
  return !relative.empty() && relative != "." && *relative.begin() != "..";
}

}  // namespace

nlohmann::json DeleteModelLibraryPaths(
    const nlohmann::json& paths,
    const std::string& storage_root) {
  if (storage_root.empty() || !fs::path(storage_root).is_absolute()) {
    throw std::runtime_error("The node has no absolute storage root for model files.");
  }
  if (!paths.is_array() || paths.empty()) {
    throw std::runtime_error("The model delete assignment has no paths.");
  }
  const fs::path root = fs::weakly_canonical(fs::path(storage_root));

  std::vector<fs::path> checked;
  for (const auto& value : paths) {
    if (!value.is_string()) {
      throw std::runtime_error("A model delete path is not a string.");
    }
    const fs::path path = fs::path(value.get<std::string>()).lexically_normal();
    if (!path.is_absolute() || !IsStrictlyInside(path, root)) {
      throw std::runtime_error(
          "The model delete path is not inside the node storage root: " +
          path.string());
    }
    // A symbolic link in a parent directory must not lead out of the root.
    const fs::path parent = fs::weakly_canonical(path.parent_path());
    if (parent != root && !IsStrictlyInside(parent, root)) {
      throw std::runtime_error(
          "The model delete path leads out of the node storage root: " +
          path.string());
    }
    checked.push_back(parent / path.filename());
  }

  nlohmann::json deleted = nlohmann::json::array();
  nlohmann::json missing = nlohmann::json::array();
  for (const auto& path : checked) {
    std::error_code error;
    const auto status = fs::symlink_status(path, error);
    if (error || !fs::exists(status)) {
      missing.push_back(path.string());
      continue;
    }
    // remove_all does not follow a symbolic link; it removes the link only.
    fs::remove_all(path, error);
    if (error) {
      throw std::runtime_error(
          "Could not delete " + path.string() + ": " + error.message());
    }
    deleted.push_back(path.string());
  }
  return {{"deleted", deleted}, {"missing", missing}};
}

}  // namespace naim::hostd
