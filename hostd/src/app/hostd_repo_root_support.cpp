#include "naim/host/app/hostd_repo_root_support.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "naim/core/platform_compat.h"
#include "naim/state/plane_field_checks.h"

namespace naim::hostd {

bool HostdRepoRootSupport::LooksLikeNaimRepoRoot(const std::filesystem::path& path) {
  std::error_code error;
  return std::filesystem::exists(path / "scripts" / "build-runtime-images.sh", error) && !error &&
         std::filesystem::exists(path / "runtime" / "base" / "Dockerfile", error) && !error;
}

std::optional<std::filesystem::path> HostdRepoRootSupport::FindRepoRootFromPath(
    std::filesystem::path current) {
  while (!current.empty()) {
    if (LooksLikeNaimRepoRoot(current)) {
      return current;
    }
    const auto parent = current.parent_path();
    if (parent.empty() || parent == current) {
      break;
    }
    current = parent;
  }
  return std::nullopt;
}

std::optional<std::filesystem::path> HostdRepoRootSupport::FindRepoRootInSiblingRepos(
    std::filesystem::path current) {
  while (!current.empty()) {
    const auto candidate = current / "repos" / "naim-node";
    if (LooksLikeNaimRepoRoot(candidate)) {
      return candidate;
    }
    const auto parent = current.parent_path();
    if (parent.empty() || parent == current) {
      break;
    }
    current = parent;
  }
  return std::nullopt;
}

std::optional<std::filesystem::path> HostdRepoRootSupport::DetectNaimRepoRootNear(
    const std::filesystem::path& start) {
  if (const auto from_path = FindRepoRootFromPath(start); from_path.has_value()) {
    return from_path;
  }
  return FindRepoRootInSiblingRepos(start);
}

std::string HostdRepoRootSupport::StripBundlePrefixIfPresent(const std::string& value) {
  constexpr std::string_view kBundlePrefix = "bundle://";
  if (value.rfind(kBundlePrefix.data(), 0) == 0) {
    return value.substr(kBundlePrefix.size());
  }
  return value;
}

std::optional<std::filesystem::path> HostdRepoRootSupport::DetectNaimRepoRoot() const {
  if (const char* configured = std::getenv("NAIM_REPO_ROOT");
      configured != nullptr && *configured != '\0') {
    const std::filesystem::path candidate(configured);
    if (LooksLikeNaimRepoRoot(candidate)) {
      return candidate.lexically_normal();
    }
  }
  try {
    if (const auto from_cwd = DetectNaimRepoRootNear(std::filesystem::current_path());
        from_cwd.has_value()) {
      return from_cwd;
    }
  } catch (...) {
  }

  const std::string executable_path = naim::platform::ExecutablePath();
  if (executable_path.empty()) {
    return std::nullopt;
  }
  return DetectNaimRepoRootNear(std::filesystem::path(executable_path).parent_path());
}

std::optional<std::filesystem::path> HostdRepoRootSupport::ResolvePlaneOwnedPath(
    const naim::DesiredState& state,
    const std::string& relative_path,
    const std::string& artifacts_root) const {
  const std::string normalized_path = StripBundlePrefixIfPresent(relative_path);
  namespace fs = std::filesystem;
  const fs::path plane(state.plane_name);
  if (!IsRelativePlanePath(normalized_path) || !IsRelativePlanePath(state.plane_name) ||
      plane.has_parent_path()) {
    return std::nullopt;
  }

  std::vector<fs::path> roots;
  if (!artifacts_root.empty()) roots.emplace_back(artifacts_root);
  // Sibling checkouts are available only with an operator-configured repository.
  const char* configured = std::getenv("NAIM_REPO_ROOT");
  if (configured && fs::path(configured).is_absolute() && LooksLikeNaimRepoRoot(configured)) {
    const auto repo = fs::canonical(configured);
    if (plane != repo.filename()) roots.push_back(repo.parent_path());
  }
  for (const auto& root : roots) {
    std::error_code error;
    const auto base = fs::canonical(root, error);
    if (error || base == base.root_path()) continue;
    const auto folder = base / plane;
    if (fs::is_symlink(folder, error) || error) continue;
    const auto script = fs::canonical(folder / normalized_path, error);
    if (error || !fs::is_regular_file(script, error)) continue;
    const auto relative = script.lexically_relative(folder);
    if (IsRelativePlanePath(relative.string())) return script;
  }
  return std::nullopt;
}

}  // namespace naim::hostd
