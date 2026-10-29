#include "naim/execution/task_files.h"

#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <stdexcept>

using namespace naim::execution;
namespace {
void expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class F> void rejects(F run, const char *message) {
  bool failed = false;
  try {
    run();
  } catch (const std::exception &) {
    failed = true;
  }
  expect(failed, message);
}
} // namespace
int main() try {
  const auto root =
      std::filesystem::temp_directory_path() /
      ("maglev-native-files-" + std::to_string(std::random_device{}()));
  expect(std::filesystem::create_directory(root),
         "temporary directory collision");
  const auto task = root / "task", private_root = root / "private";
  std::filesystem::create_directory(task);
  std::filesystem::create_directory(private_root);
  try {
    TaskFilePolicy policy;
    policy.protected_paths = {private_root};
    const std::string bytes("a\0b\r\nПривет", 17);
    TaskFile::write(task, "nested/file.cpp", bytes, policy);
    TaskFile file(task, "nested/file.cpp", policy);
    expect(file.read_bytes(100) == bytes, "native file read changed bytes");
    rejects([&] { file.read_bytes(2); }, "file read ignored its byte limit");
    TaskFile::write(task, "nested/file.cpp", "replacement", policy);
    expect(file.read_bytes(100) == bytes,
           "atomic replacement changed the pinned old inode");
    expect(TaskFile(task, "nested/file.cpp", policy).read_bytes(100) ==
               "replacement",
           "atomic replacement was not visible to a new reader");
    file.copy_to_private(private_root / "snapshot", 100);
    TaskFile::copy_from_private(task, "restored.cpp", private_root / "snapshot",
                                policy, 100);
    expect(TaskFile(task, "restored.cpp", policy).read_bytes(100) == bytes,
           "native checkpoint changed bytes");
    rejects([&] { TaskFile(task, "../private/snapshot", policy); },
            "parent escape was admitted");
    rejects([&] { TaskFile(root, "private/snapshot", policy); },
            "protected state was readable");
    std::filesystem::create_symlink(private_root / "snapshot",
                                    task / "leaf-link");
    rejects([&] { TaskFile(task, "leaf-link", policy); },
            "file symlink escaped the task root");
    std::filesystem::create_directory_symlink(private_root,
                                              task / "directory-link");
    rejects([&] { TaskFile::write(task, "directory-link/new", "bad", policy); },
            "directory symlink allowed a write outside the task root");
    std::filesystem::create_hard_link(private_root / "snapshot",
                                      task / "hard-link");
    rejects([&] { TaskFile(task, "hard-link", policy); },
            "ungranted hard link was readable");
    const auto null_path =
        std::filesystem::path(std::string("restored.cpp\0other", 18));
    rejects([&] { TaskFile(task, null_path, policy); },
            "null path was silently truncated");
    std::set<std::filesystem::path> listed;
    const auto admitted = std::filesystem::canonical(task);
    TaskFile::visit(task, ".", policy,
                    [&](const auto &path, bool, std::uintmax_t, std::size_t) {
                      listed.insert(path.lexically_relative(admitted));
                      return true;
                    });
    expect(listed.contains("nested") && listed.contains("nested/file.cpp") &&
               !listed.contains("leaf-link") &&
               !listed.contains("directory-link"),
           "native folder traversal omitted files or followed symbolic links");
    listed.clear();
    TaskFile::visit(task, "nested/", policy,
                    [&](const auto &path, bool, std::uintmax_t, std::size_t) {
                      listed.insert(path.lexically_relative(admitted));
                      return true;
                    });
    expect(listed.size() == 1 && listed.contains("nested/file.cpp"),
           "folder traversal rejected a trailing directory separator");
    std::stop_source stop;
    policy.cancellation = stop.get_token();
    stop.request_stop();
    rejects([&] { TaskFile::write(task, "cancelled", "bad", policy); },
            "cancelled write was committed");
    expect(!std::filesystem::exists(task / "cancelled"),
           "cancelled write left a target file");
    TaskFile::remove(task, "restored.cpp", TaskFilePolicy{});
    expect(!TaskFile::exists(task, "restored.cpp", policy),
           "native file removal failed");
    std::filesystem::remove_all(root);
    std::cout << "native files: pinned reads, exact writes, checkpoints and "
                 "path bounds PASS\n";
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
} catch (const std::exception &error) {
  std::cerr << "native files: " << error.what() << '\n';
  return 1;
}
