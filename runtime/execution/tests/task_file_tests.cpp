#include "naim/execution/task_copy.h"
#include "naim/execution/task_files.h"
#include "naim/execution/workspace_file_protocol.h"
#include <sys/stat.h>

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
    expect(file.content_sha256(100) == workspace_file_content_sha256(bytes),
           "Streaming checksum did not retain the pinned old inode");
    rejects([&] { file.content_sha256(2); },
            "Streaming checksum ignored its byte policy");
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
    std::size_t link_entries = 0;
    TaskFile::visit_entries(task, ".", policy, [&](const TaskFileEntry &entry) {
      if (entry.kind == TaskFileKind::SymbolicLink) {
        ++link_entries;
        expect(!entry.link_target.empty(),
               "Native traversal lost a link target");
      }
      return true;
    });
    expect(link_entries == 2,
           "Exact traversal followed or omitted symbolic links");
    const auto source = std::filesystem::canonical(root) / "project";
    std::filesystem::create_directory(source);
    TaskFile::write(source, "program/run.sh", "#!/bin/sh\necho exact\n", {});
    std::filesystem::permissions(source / "program/run.sh",
                                 static_cast<std::filesystem::perms>(0755));
    TaskFile::write(source, "items/one file\nname", bytes, {});
    std::filesystem::create_symlink("run.sh", source / "program/alias");
    std::filesystem::create_symlink(source / "program/run.sh",
                                    source / "absolute-link");
    std::filesystem::permissions(private_root,
                                 std::filesystem::perms::owner_all);
    const auto destination =
        std::filesystem::canonical(private_root) / "task-copy";
    const auto copied = create_task_copy(source, destination, "/workspace", {});
    expect(copied.bytes ==
               bytes.size() + std::string("#!/bin/sh\necho exact\n").size(),
           "The task copy did not account for actual file bytes");
    expect(TaskFile(destination, "items/one file\nname", {}).read_bytes(100) ==
                   bytes &&
               TaskFile(destination, "program/run.sh", {}).mode() == 0755,
           "The task copy changed literal paths, bytes or executable mode");
    expect(std::filesystem::read_symlink(destination / "program/alias") ==
                   "run.sh" &&
               std::filesystem::read_symlink(destination / "absolute-link") ==
                   "/workspace/program/run.sh",
           "The task copy expanded links or lost their sandbox target");
    TaskFile::write(destination, "program/run.sh", "private change", {});
    expect(TaskFile(source, "program/run.sh", {}).read_bytes(100) ==
               "#!/bin/sh\necho exact\n",
           "Changing the private copy changed the original project");
    rejects([&] { create_task_copy(source, destination, "/workspace", {}); },
            "A task creation replay overwrote its existing private tree");
    expect(TaskFile(destination, "program/run.sh", {}).read_bytes(100) ==
               "private change",
           "A failed task creation removed an existing private tree");
    TaskCopyLimits small;
    small.file_bytes = 2;
    const auto rejected_copy = destination.parent_path() / "rejected-copy";
    rejects(
        [&] {
          create_task_copy(source, rejected_copy, "/workspace", {}, small);
        },
        "Task creation ignored its file-size policy");
    expect(!std::filesystem::exists(rejected_copy),
           "Failed task creation left a partial tree");
    expect(::mkfifo((source / "special-fixture").c_str(), 0600) == 0,
           "Cannot create the special-file fixture");
    const auto with_special =
        create_task_copy(source, rejected_copy, "/workspace", {});
    expect(with_special.unavailable_entries == 1 &&
               !std::filesystem::exists(rejected_copy / "special-fixture"),
           "Task creation imported host IPC or hid its unavailability");
    std::filesystem::create_hard_link(private_root / "snapshot",
                                      source / "outside-alias");
    const auto alias_copy = destination.parent_path() / "alias-copy";
    rejects([&] { create_task_copy(source, alias_copy, "/workspace", {}); },
            "Task creation bypassed the source hard-link policy");
    expect(!std::filesystem::exists(alias_copy),
           "A rejected outside alias left a partial task copy");
    const auto granted = root / "granted", moved = root / "moved";
    std::filesystem::create_directory(granted);
    TaskFile::write(granted, "selected.txt", "selected", {}, 0644);
    TaskFilePolicy captured;
    captured.expected_root_identity = TaskFile::RootIdentity(granted);
    expect(*captured.expected_root_identity == TaskFile::RootIdentity(granted),
           "Root identity changed without a replacement");
    TaskFile::copy_from_private(granted, "selected.txt",
                                private_root / "snapshot", captured, 100);
    expect(TaskFile(granted, "selected.txt", captured).mode() == 0644,
           "A private transfer changed existing file permissions");
    TaskFile::copy_from_private(granted, "new.txt", private_root / "snapshot",
                                captured, 100, 0640);
    expect(TaskFile(granted, "new.txt", captured).mode() == 0640,
           "A private transfer ignored explicit permissions");
    rejects(
        [&] {
          TaskFile::copy_from_private(granted, "bad-mode",
                                      private_root / "snapshot", captured, 100,
                                      04777);
        },
        "A private transfer admitted special permission bits");
    TaskFilePolicy checked = captured;
    unsigned validations = 0;
    checked.before_effect = [&] {
      ++validations;
      throw std::runtime_error("Grant withdrawn");
    };
    rejects(
        [&] {
          TaskFile::copy_from_private(granted, "selected.txt",
                                      private_root / "snapshot", checked, 100);
        },
        "A withdrawn grant committed a streaming replacement");
    expect(validations == 1 &&
               TaskFile(granted, "selected.txt", captured).read_bytes(100) ==
                   bytes,
           "The pre-commit callback ran late or changed the original");
    rejects(
        [&] { TaskFile::create_directory(granted, "blocked/sub", checked); },
        "A withdrawn grant created a parent directory");
    expect(!std::filesystem::exists(granted / "blocked"),
           "A refused folder action left a visible parent");
    rejects([&] { TaskFile::remove(granted, "selected.txt", checked); },
            "A withdrawn grant removed the selected file");
    TaskFile::create_directory(granted, "empty/nested", captured);
    TaskFile::rename(granted, "new.txt", "renamed.txt", captured);
    rejects(
        [&] {
          TaskFile::rename(granted, "renamed.txt", "selected.txt", captured);
        },
        "Exclusive rename replaced an existing destination");
    expect(TaskFile(granted, "selected.txt", captured).read_bytes(100) ==
                   bytes &&
               TaskFile::exists(granted, "renamed.txt", captured),
           "A refused rename changed either entry");
    rejects(
        [&] { TaskFile::rename(granted, "renamed.txt", "late.txt", checked); },
        "A withdrawn grant renamed an entry");
    rejects([&] { TaskFile::remove(granted, "empty", captured); },
            "A directory removal recursively removed unreviewed children");
    std::filesystem::create_symlink(private_root / "snapshot",
                                    granted / "outside-link");
    TaskFile::rename(granted, "outside-link", "moved-link", captured);
    TaskFile::remove(granted, "moved-link", captured);
    TaskFilePolicy fixture_links;
    fixture_links.allow_hard_links = true;
    expect(TaskFile(private_root, "snapshot", fixture_links).read_bytes(100) ==
               bytes,
           "Removing or renaming a link changed its outside target");
    TaskFilePolicy nested_private = captured;
    nested_private.protected_paths = {granted / "empty/nested"};
    rejects(
        [&] {
          TaskFile::rename(granted, "empty", "moved-private", nested_private);
        },
        "Renaming a parent moved private owner state");
    nested_private.protected_paths = {granted /
                                      "empty/nested/future-private-key"};
    rejects([&] { TaskFile::remove(granted, "empty/nested", nested_private); },
            "Removing an empty parent removed a protected future state path");
    TaskFile::remove(granted, "empty/nested", captured);
    TaskFile::remove(granted, "empty", captured);
    std::filesystem::rename(granted, moved);
    std::filesystem::create_directory(granted);
    TaskFile::write(granted, "selected.txt", "replacement root", {});
    rejects([&] { TaskFile(granted, "selected.txt", captured); },
            "A replaced folder retained read authority");
    rejects([&] { TaskFile::write(granted, "selected.txt", "bad", captured); },
            "A replaced folder retained write authority");
    rejects(
        [&] {
          TaskFile::copy_from_private(granted, "copy.txt",
                                      private_root / "snapshot", captured, 100);
        },
        "A replaced folder retained transfer authority");
    rejects([&] { TaskFile::exists(granted, "selected.txt", captured); },
            "A replaced folder retained metadata authority");
    rejects(
        [&] {
          TaskFile::visit_entries(granted, ".", captured,
                                  [](const TaskFileEntry &) { return true; });
        },
        "A replaced folder retained list authority");
    rejects([&] { TaskFile::remove(granted, "selected.txt", captured); },
            "A replaced folder retained remove authority");
    expect(TaskFile(granted, "selected.txt", {}).read_bytes(100) ==
               "replacement root",
           "A refused operation changed the replacement folder");
    expect(
        TaskFile(moved, "selected.txt", captured).read_bytes(100) == bytes,
        "An unchanged selected folder lost its stable identity after a rename");
    std::filesystem::remove_all(granted);
    std::filesystem::create_directory_symlink(moved, granted);
    rejects([&] { TaskFile::RootIdentity(granted); },
            "A symbolic link was accepted as a newly selected root");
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
