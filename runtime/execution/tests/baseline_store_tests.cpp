#include "naim/execution/baseline_store.h"
#include "naim/execution/workspace_file_protocol.h"
#include <iostream>
#include <limits>
#include <unistd.h>

using namespace naim::execution;
namespace {
void expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class F> void rejects(F operation, const char *message) {
  bool failed = false;
  try {
    operation();
  } catch (const std::exception &) {
    failed = true;
  }
  expect(failed, message);
}
struct Scratch {
  std::filesystem::path root;
  Scratch() {
    char pattern[] = "/tmp/naim-baseline-XXXXXX";
    const auto created = ::mkdtemp(pattern);
    if (!created)
      throw std::runtime_error(
          "The baseline fixture cannot create private storage");
    root = std::filesystem::canonical(created);
  }
  ~Scratch() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }
};
} // namespace
int main() {
  try {
    Scratch scratch;
    std::string initial = "Привет\r\n";
    initial.append("\0binary\xff", 8);
    initial.append(4096, 'x');
    TaskFile::write(scratch.root, "source", initial, {});
    TaskFile::write(scratch.root, "same", initial, {});
    const auto sha = workspace_file_content_sha256(initial);
    BaselineStore store(scratch.root / "blobs");
    const TaskFile first(scratch.root, "source", {});
    store.Capture(first, sha, initial.size());
    const auto bytes = store.StoredBytes();
    expect(bytes < initial.size(),
           "The repeated source bytes were not compressed");
    expect(store.Read(sha, initial.size(), initial.size()) == initial,
           "The baseline lost exact Unicode, CRLF or binary bytes");
    const TaskFile stable(scratch.root, "same", {});
    store.Capture(stable, sha, initial.size());
    expect(store.StoredBytes() == bytes,
           "Identical starting files duplicated baseline storage");
    TaskFile::write(scratch.root, "source", "changed source", {});
    expect(store.Read(sha, initial.size(), initial.size()) == initial,
           "Changing the working file changed the retained baseline");
    BaselineStore restored(scratch.root / "blobs");
    expect(
        restored.Read(sha, initial.size(), initial.size()) == initial &&
            restored.StoredBytes() == bytes,
        "Restart lost a retained starting version or its storage accounting");
    rejects([&] { store.Read(sha, initial.size(), initial.size() - 1); },
            "A baseline exceeded its view limit");
    rejects([&] { store.Read(sha, initial.size() - 1, initial.size()); },
            "A baseline returned a partial source as complete");
    rejects(
        [&] { store.Capture(stable, std::string(64, '0'), initial.size()); },
        "A baseline accepted bytes under another checksum");
    expect(!TaskFile::exists(scratch.root / "blobs",
                             std::string(64, '0') + ".gz", {}),
           "Failed capture retained an unpublished blob");
    rejects([&] { store.Read("../source", 1, 1); },
            "A baseline key escaped its folder");
    BaselineStoragePolicy policy;
    policy.compressed_bytes = 1;
    BaselineStore bounded(scratch.root / "bounded", policy);
    rejects([&] { bounded.Capture(stable, sha, initial.size()); },
            "Compressed storage exceeded its byte policy");
    expect(std::filesystem::is_empty(scratch.root / "bounded"),
           "A failed bounded capture retained temporary bytes");
    policy = {};
    policy.reserve_bytes = std::numeric_limits<std::uintmax_t>::max();
    BaselineStore reserve(scratch.root / "reserve", policy);
    rejects([&] { reserve.Capture(stable, sha, initial.size()); },
            "Baseline capture consumed the free disk reserve");
    expect(std::filesystem::is_empty(scratch.root / "reserve"),
           "A disk-reserve failure retained a partial baseline");
    std::stop_source stop;
    stop.request_stop();
    policy = {};
    policy.cancellation = stop.get_token();
    BaselineStore cancelled(scratch.root / "cancelled", policy);
    rejects([&] { cancelled.Capture(stable, sha, initial.size()); },
            "Cancelled baseline capture continued");
    expect(std::filesystem::is_empty(scratch.root / "cancelled"),
           "Cancelled capture created a baseline blob");
    TaskFile::write(scratch.root, "empty", "", {});
    const auto empty_sha = workspace_file_content_sha256("");
    store.Capture(TaskFile(scratch.root, "empty", {}), empty_sha, 0);
    expect(store.Read(empty_sha, 0, 0).empty(),
           "An empty starting file was lost");
    const auto zip = sha + ".gz";
    const auto compressed =
        TaskFile(scratch.root / "blobs", zip, {}).read_bytes(65536);
    TaskFile::write(scratch.root / "blobs", zip,
                    compressed.substr(0, compressed.size() - 8), {});
    rejects([&] { restored.Read(sha, initial.size(), initial.size()); },
            "An incomplete gzip stream was accepted as a full baseline");
    TaskFile::write(scratch.root / "blobs", zip, compressed + "trailing", {});
    rejects([&] { restored.Read(sha, initial.size(), initial.size()); },
            "Trailing bytes were accepted as a complete baseline");
    TaskFile::write(scratch.root / "blobs", zip, "damaged", {});
    rejects([&] { restored.Read(sha, initial.size(), initial.size()); },
            "A damaged baseline was returned under the original checksum");
    std::filesystem::create_directory_symlink(scratch.root / "blobs",
                                              scratch.root / "alias");
    rejects([&] { BaselineStore alias(scratch.root / "alias"); },
            "A baseline store followed a substituted folder");
    std::cout << "Retained baselines: exact bytes, deduplication, restart, "
                 "limits, corruption and cancellation PASS\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
