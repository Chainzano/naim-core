#include "naim/execution/baseline_store.h"
#include "naim/execution/detail/windows_support.h"
#include "naim/execution/reviewed_file_changes.h"
#include "naim/execution/task_copy.h"
#include "naim/execution/task_files.h"
#include "naim/execution/workspace_file_protocol.h"
#include <aclapi.h>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace naim::execution;
namespace win = naim::execution::detail::windows;
namespace {
using namespace std::string_literals;
void expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class F> void rejects(F action, const char *message) {
  try {
    action();
  } catch (const std::exception &) {
    return;
  }
  throw std::runtime_error(message);
}
void check(const std::filesystem::path &root) {
  const auto source = root / L"source Кириллица", state = root / "state";
  win::private_directory(source);
  win::private_directory(state);
  const std::string bytes = "line\r\nПривет\0tail"s;
  TaskFile::write(source, L"nested/имя.txt", bytes, {});
  {
    bool cancelled = false;
    TaskFilePolicy cancellable;
    cancellable.cancellation_probe = [&] { return cancelled; };
    TaskFile opened(source, L"nested/имя.txt", cancellable);
    cancelled = true;
    rejects([&] { opened.read_bytes(100); },
            "A pinned read ignored request cancellation");
    rejects(
        [&] { TaskFile::write(source, "cancelled.txt", "bad", cancellable); },
        "A cancelled request wrote a file");
    expect(!TaskFile::exists(source, "cancelled.txt", {}),
           "A cancelled write left a file");
  }
  {
    TaskFile file(source, L"nested/имя.txt", {});
    expect(file.read_bytes(100) == bytes, "A native read changed bytes");
    expect(file.content_sha256(100) == workspace_file_content_sha256(bytes),
           "A native checksum changed bytes");
    rejects([&] { file.read_bytes(2); }, "A native read ignored its limit");
    TaskFile::write(source, L"nested/имя.txt", "new", {});
    expect(file.read_bytes(100) == bytes,
           "An atomic replacement changed a pinned file");
    expect(TaskFile(source, L"nested/имя.txt", {}).read_bytes(100) == "new",
           "A replacement was not visible");
    const auto snapshot = file.descriptor_path();
    std::ifstream stream(snapshot, std::ios::binary);
    expect(std::string(std::istreambuf_iterator<char>(stream), {}) == bytes,
           "A parser reopened a different source file");
    file.copy_to_private(state / "copy", 100);
    expect(TaskFile(state, "copy", {}).read_bytes(100) == bytes,
           "A checkpoint changed bytes");
    BaselineStoragePolicy bounds;
    bounds.reserve_bytes = 0;
    BaselineStore baselines(state / "baselines", bounds);
    const auto sha = workspace_file_content_sha256(bytes);
    baselines.Capture(file, sha, bytes.size());
    expect(baselines.Read(sha, bytes.size(), 100) == bytes,
           "A compressed baseline changed bytes");
  }
  TaskCopyLimits copy_limits;
  copy_limits.reserve_bytes = 0;
  const auto copied = create_task_copy(source, state / "task-copy",
                                       state / "task-copy", {}, copy_limits);
  expect(copied.bytes == 3 &&
             TaskFile(state / "task-copy", L"nested/имя.txt", {})
                     .read_bytes(100) == "new",
         "A private task copy changed source names or bytes");
  TaskFile::write(state / "task-copy", L"nested/имя.txt", "private change", {});
  expect(TaskFile(source, L"nested/имя.txt", {}).read_bytes(100) == "new",
         "A private task change modified the original");
  TaskFile::write(source, "outside", "unchanged", {});
  std::filesystem::create_hard_link(source / "outside", source / "alias");
  rejects([&] { TaskFile(source, "alias", {}); },
          "An ungranted hard link was readable");
  rejects([&] { TaskFile::write(source, "alias", "bad", {}); },
          "An ungranted hard link was writable");
  std::ifstream outside(source / "outside", std::ios::binary);
  expect(std::string(std::istreambuf_iterator<char>(outside), {}) ==
             "unchanged",
         "A failed write changed an outside alias");
  outside.close();
  rejects([&] { TaskFile(source, "../state/copy", {}); },
          "A parent escape was admitted");
  rejects([&] { TaskFile(source, L"nested/имя.txt:stream", {}); },
          "An alternate data stream was admitted");
  rejects(
      [&] {
        TaskFile(source, std::filesystem::path(std::wstring(L"bad\0name", 8)),
                 {});
      },
      "A null path was admitted");
  TaskFilePolicy protected_state;
  protected_state.protected_paths = {state};
  rejects([&] { TaskFile(root, "state/copy", protected_state); },
          "Protected state was readable");
  std::size_t visited = 0;
  TaskFile::visit(source, "nested", {}, [&](const auto &, bool, auto, auto) {
    ++visited;
    return true;
  });
  expect(visited == 1, "Directory traversal returned the wrong entries");
  TaskFilePolicy revoked;
  revoked.before_effect = [] { throw std::runtime_error("Grant withdrawn"); };
  rejects([&] { TaskFile::write(source, L"nested/имя.txt", "bad", revoked); },
          "A revoked grant changed a file");
  expect(TaskFile(source, L"nested/имя.txt", {}).read_bytes(100) == "new",
         "A refused write changed the original");
  TaskFile::create_directory(source, "empty/child", {});
  TaskFile::rename(source, "empty/child", "empty/moved", {});
  TaskFile::remove(source, "empty/moved", {});
  TaskFile::remove(source, "empty", {});
  TaskFilePolicy selected;
  selected.expected_root_identity = TaskFile::RootIdentity(source);
  {
    ReviewedFileChanges changes(source, state / "review-state", "fixture",
                                "binding", {});
    const auto selected_path = std::filesystem::path(L"nested/имя.txt");
    const auto before = changes.Read(selected_path);
    const FileVersion target{"fixture-target", bytes, true, 0600};
    const auto review = changes.Prepare(selected_path, before, target);
    const auto id = review.at("reviewId").get<std::string>();
    expect(changes.Apply(id).at("effect") == "applied",
           "A native review could not be applied");
    expect(changes.Read(selected_path).bytes == bytes,
           "A native review changed Unicode paths or bytes");
    TaskFile::write(source, selected_path, "later change", {});
    expect(changes.Apply(id).at("effect") == "applied" &&
               changes.Read(selected_path).bytes == "later change",
           "A repeated review replayed its effect");
  }
  std::filesystem::rename(source, root / "old-source");
  win::private_directory(source);
  TaskFile::write(source, "new", "replacement", {});
  rejects([&] { TaskFile(source, "new", selected); },
          "A replaced root retained its grant");
  rejects([&] { TaskFile::exists(source, "missing", selected); },
          "A replaced root retained metadata access");
  auto directory = win::open_directory(state);
  win::require_private(directory.get());
  std::cout << "Windows files: exact bytes, pinned replacement, Unicode, "
               "baseline, identity, aliases and revoked grants PASS\n";
}
} // namespace
int main() {
  using namespace std::string_literals;
  const auto root = std::filesystem::temp_directory_path() /
                    ("naim-windows-files-" + win::nonce());
  try {
    win::private_directory(root);
    check(root);
    std::filesystem::remove_all(root);
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    return 1;
  }
}
