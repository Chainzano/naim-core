#include "naim/host/app/hostd_repo_root_support.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "naim/core/platform_compat.h"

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
  if (normalized_path.empty()) {
    return std::nullopt;
  }

  const std::filesystem::path input(normalized_path);
  if (input.is_absolute()) {
    std::error_code error;
    if (std::filesystem::exists(input, error) && !error) {
      return input.lexically_normal();
    }
    return std::nullopt;
  }

  std::vector<std::filesystem::path> candidates;
  try {
    candidates.push_back(std::filesystem::current_path() / input);
  } catch (...) {
  }

  if (!artifacts_root.empty()) {
    candidates.push_back(std::filesystem::path(artifacts_root) / state.plane_name / input);
  }

  if (const auto naim_repo_root = DetectNaimRepoRoot(); naim_repo_root.has_value()) {
    candidates.push_back(*naim_repo_root / input);
    candidates.push_back(naim_repo_root->parent_path() / state.plane_name / input);
  }

  for (const auto& candidate : candidates) {
    std::error_code error;
    if (std::filesystem::exists(candidate, error) && !error) {
      return candidate.lexically_normal();
    }
  }
  return std::nullopt;
}

}  // namespace naim::hostd
