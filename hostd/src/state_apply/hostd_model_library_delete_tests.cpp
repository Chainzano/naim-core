#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/host/state_apply/hostd_model_library_delete.h"

namespace {

namespace fs = std::filesystem;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void WriteFile(const fs::path& path) {
  fs::create_directories(path.parent_path());
  std::ofstream(path) << "model";
}

bool Throws(const nlohmann::json& paths, const fs::path& root) {
  try {
    naim::hostd::DeleteModelLibraryPaths(paths, root.string());
  } catch (const std::runtime_error&) {
    return true;
  }
  return false;
}

}  // namespace

int hostd_model_library_delete_tests() {
  const fs::path temp =
      fs::temp_directory_path() /
      ("naim-hostd-model-delete-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const fs::path root = temp / "storage";
  const fs::path outside = temp / "outside";
  WriteFile(root / "models" / "a" / "config.json");
  WriteFile(root / "models" / "b.gguf");
  WriteFile(outside / "keep.gguf");
  fs::create_directory_symlink(outside, root / "linked");

  // Paths outside the storage root, the root itself, a ".." escape, and a
  // path through a symbolic link to another directory are refused, and
  // nothing is deleted.
  Expect(Throws({(outside / "keep.gguf").string()}, root), "a path outside the root was accepted");
  Expect(Throws({root.string()}, root), "the storage root itself was accepted");
  Expect(Throws({(root / "models" / ".." / ".." / "outside").string()}, root),
         "a .. escape was accepted");
  Expect(Throws({(root / "linked" / "keep.gguf").string()}, root),
         "a path through a symbolic link out of the root was accepted");
  Expect(Throws({"models/b.gguf"}, root), "a relative path was accepted");
  Expect(Throws(nlohmann::json::array(), root), "an empty path list was accepted");
  Expect(Throws({(root / "models" / "b.gguf").string(), (outside / "keep.gguf").string()}, root) &&
             fs::exists(root / "models" / "b.gguf"),
         "a refused list must not delete its valid paths");
  Expect(fs::exists(outside / "keep.gguf"), "a file outside the root was deleted");

  // A directory, a file, a missing path, and the symbolic link itself.
  const auto receipt = naim::hostd::DeleteModelLibraryPaths(
      {(root / "models" / "a").string(),
       (root / "models" / "b.gguf").string(),
       (root / "models" / "missing.gguf").string(),
       (root / "linked").string()},
      root.string());
  Expect(receipt.at("deleted").size() == 3, "three paths must be deleted: " + receipt.dump());
  Expect(receipt.at("missing").size() == 1, "one path must be missing: " + receipt.dump());
  Expect(!fs::exists(root / "models" / "a") && !fs::exists(root / "models" / "b.gguf"),
         "the model files were not deleted");
  Expect(!fs::exists(fs::symlink_status(root / "linked")), "the symbolic link was not deleted");
  Expect(fs::exists(outside / "keep.gguf"), "deleting a link deleted its target");

  std::error_code error;
  fs::remove_all(temp, error);
  std::cout << "hostd model library delete tests passed\n";
  return 0;
}
