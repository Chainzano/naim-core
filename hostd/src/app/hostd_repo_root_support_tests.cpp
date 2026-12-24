#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/host/app/hostd_repo_root_support.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class CurrentPathGuard {
public:
  explicit CurrentPathGuard(const std::filesystem::path& new_path)
    : old_path_(std::filesystem::current_path()) {
    std::filesystem::current_path(new_path);
  }

  ~CurrentPathGuard() {
    std::error_code error;
    std::filesystem::current_path(old_path_, error);
  }

private:
  std::filesystem::path old_path_;
};

void Touch(const std::filesystem::path& path, const std::string& contents = {}) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path);
  output << contents;
}

naim::DesiredState BuildDesiredState(const std::string& plane_name) {
  naim::DesiredState state;
  state.plane_name = plane_name;
  return state;
}

}  // namespace

int hostd_repo_root_support_tests() {
  namespace fs = std::filesystem;
  const fs::path temp_root =
    fs::temp_directory_path() /
    ("naim-hostd-repo-root-support-tests-" +
     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code cleanup_error;
  fs::remove_all(temp_root, cleanup_error);

  const fs::path repo_root = temp_root / "backups" / "operator" / "repos" / "naim-node";
  const fs::path plane_root = temp_root / "backups" / "operator" / "repos" / "lt-cypher-ai";
  const fs::path build_root =
    temp_root / "backups" / "operator" / "builds" / "naim-node-build" / "linux" / "x64";
  const fs::path artifacts_root = temp_root / "artifacts";

  Touch(repo_root / "scripts" / "build-runtime-images.sh", "#!/bin/sh\n");
  Touch(repo_root / "runtime" / "base" / "Dockerfile", "FROM scratch\n");
  Touch(plane_root / "deploy" / "scripts" / "post-deploy.sh", "#!/bin/sh\n");
  Touch(artifacts_root / "lt-cypher-ai" / "deploy" / "scripts" / "artifact-hook.sh",
        "#!/bin/sh\n");
  fs::create_directories(build_root);
  setenv("NAIM_REPO_ROOT", repo_root.string().c_str(), 1);

  {
    CurrentPathGuard guard(build_root);
    const naim::hostd::HostdRepoRootSupport support;
    const auto repo = support.DetectNaimRepoRoot();
    Expect(repo.has_value(), "repo root should be detected from split builds/repos layout");
    Expect(repo->lexically_normal() == repo_root.lexically_normal(),
           "detected repo root should match repos/naim-node");

    const auto plane_script = support.ResolvePlaneOwnedPath(
      BuildDesiredState("lt-cypher-ai"),
      "deploy/scripts/post-deploy.sh",
      artifacts_root.string());
    Expect(plane_script.has_value(), "sibling plane hook should resolve");
    Expect(
      plane_script->lexically_normal() ==
        (plane_root / "deploy" / "scripts" / "post-deploy.sh").lexically_normal(),
      "sibling plane hook path should match");

    const auto plane = BuildDesiredState("lt-cypher-ai");
    Touch(build_root / "local.sh");
    fs::create_symlink(build_root / "local.sh", plane_root / "external.sh");
    for (const auto& path : {std::string("local.sh"), std::string("../local.sh"),
                             std::string("external.sh"), (build_root / "local.sh").string(),
                             std::string("deploy/scripts")}) {
      Expect(!support.ResolvePlaneOwnedPath(plane, path, artifacts_root.string()),
             "only regular scripts within the plane directory should resolve");
    }
    Expect(!support.ResolvePlaneOwnedPath(BuildDesiredState(".."), "local.sh",
                                          artifacts_root.string()),
           "a plane must identify one directory");

    const auto artifact_script = support.ResolvePlaneOwnedPath(
      BuildDesiredState("lt-cypher-ai"),
      "bundle://deploy/scripts/artifact-hook.sh",
      artifacts_root.string());
    Expect(artifact_script.has_value(), "artifact hook should resolve");
    Expect(
      artifact_script->lexically_normal() ==
        (artifacts_root / "lt-cypher-ai" / "deploy" / "scripts" / "artifact-hook.sh")
          .lexically_normal(),
      "artifact hook path should match");
  }

  fs::remove_all(temp_root, cleanup_error);
  unsetenv("NAIM_REPO_ROOT");
  std::cout << "ok: detect-repo-root-from-split-build-layout\n";
  std::cout << "ok: resolve-plane-hook-from-sibling-repo\n";
  std::cout << "ok: resolve-plane-hook-from-artifacts\n";
  return 0;

}
