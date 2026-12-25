#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

#include "naim/host/app/hostd_file_support.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(
      std::istreambuf_iterator<char>(input),
      std::istreambuf_iterator<char>());
}

}  // namespace

int hostd_file_support_tests() {
  namespace fs = std::filesystem;
  const naim::hostd::HostdFileSupport support;
  const fs::path temp_root =
    fs::canonical(fs::temp_directory_path()) /
    ("naim-hostd-file-support-tests-" +
     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code cleanup_error;
  fs::remove_all(temp_root, cleanup_error);

  {
    const fs::path file_path = temp_root / "nested" / "demo.txt";
    support.WriteTextFile(file_path.string(), "hello");
    Expect(fs::exists(file_path), "WriteTextFile should create the file");
    Expect(ReadFile(file_path) == "hello", "WriteTextFile should persist contents");
  }

  {
    const fs::path file_path = temp_root / "parent-only" / "demo.txt";
    support.EnsureParentDirectory(file_path.string());
    Expect(
      fs::exists(file_path.parent_path()),
      "EnsureParentDirectory should create the parent directory");
  }

  {
    const fs::path file_path = temp_root / "delete-me.txt";
    support.WriteTextFile(file_path.string(), "bye");
    support.RemoveFileIfExists(file_path.string());
    Expect(!fs::exists(file_path), "RemoveFileIfExists should remove the file");
  }

#if !defined(_WIN32)
  {
    const fs::path snapshot = temp_root / "snapshots" / "new" / "desired-state.v2.json";
    support.WriteStateSnapshot(snapshot.string(), "first snapshot");
    Expect(fs::is_regular_file(snapshot) && ReadFile(snapshot) == "first snapshot",
           "WriteStateSnapshot should create missing directories and write a regular file");

    std::ifstream original(snapshot, std::ios::binary);
    Expect(original.is_open(), "the test should open the original snapshot before replacement");
    support.WriteStateSnapshot(snapshot.string(), "updated snapshot");
    Expect(ReadFile(snapshot) == "updated snapshot",
           "WriteStateSnapshot should replace an existing snapshot");
    const std::string original_contents{
        std::istreambuf_iterator<char>(original), std::istreambuf_iterator<char>()};
    Expect(original_contents == "first snapshot",
           "an open reader must still see the original file after snapshot replacement");
  }
#endif

  {
    const auto protected_dir = temp_root / "snapshot-fixtures";
    fs::create_directory(protected_dir);
    const auto protected_file = protected_dir / "original.json";
    std::ofstream(protected_file) << "original fixture";
    const auto expect_rejected = [&](const fs::path& path, const std::string& reason) {
      bool rejected = false;
      try {
        support.WriteStateSnapshot(path.string(), "replacement fixture");
      } catch (const std::exception&) {
        rejected = true;
      }
      Expect(rejected, "WriteStateSnapshot should refuse " + reason);
      Expect(ReadFile(protected_file) == "original fixture",
             "refusing " + reason + " must preserve the fixture bytes");
    };

#if defined(_WIN32)
    expect_rejected(protected_file, "snapshot replacement on Windows");
#else
    fs::create_directory(protected_dir / "nested");
    expect_rejected(protected_dir / "nested" / ".." / "original.json",
                    "a parent path component");

    const auto linked_file = temp_root / "linked-snapshot.json";
    fs::create_symlink(protected_file, linked_file);
    expect_rejected(linked_file, "a symbolic link at the destination");
    Expect(fs::is_symlink(linked_file), "refusal must leave the destination link intact");

    const auto linked_parent = temp_root / "linked-snapshot-parent";
    fs::create_directory_symlink(protected_dir, linked_parent);
    expect_rejected(linked_parent / "original.json", "a symbolic link in the parent path");
    Expect(fs::is_symlink(linked_parent), "refusal must leave the parent link intact");

    const auto hard_link = temp_root / "hard-link.json";
    fs::create_hard_link(protected_file, hard_link);
    expect_rejected(hard_link, "a file with multiple hard links");
#endif
  }

  fs::remove_all(temp_root, cleanup_error);
  std::cout << "ok: hostd-file-support-write\n";
  std::cout << "ok: hostd-file-support-parent-directory\n";
  std::cout << "ok: hostd-file-support-remove\n";
  std::cout << "ok: hostd-file-support-snapshot\n";
  return 0;
}
