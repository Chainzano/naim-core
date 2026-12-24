#include "naim/security/crypto_utils.h"
#include "naim/storage/file_batch.h"
#include <archive.h>
#include <archive_entry.h>
#include <chrono>
#include <future>
#include <latch>
#include <cstdlib>
#include <iostream>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace {
void Expect(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}
template <typename F> void Reject(F action, const char *message) {
  bool rejected = false;
  try {
    action();
  } catch (const std::exception &) {
    rejected = true;
  }
  Expect(rejected, message);
}
} // namespace
int file_batch_tests() {
  namespace fs = std::filesystem;
  using Json = nlohmann::json;
  using namespace naim::storage;
  const auto root =
      fs::temp_directory_path() /
      ("naim-file-batch-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root / "source");
  fs::create_directories(root / "storage");
  struct Cleanup {
    fs::path path;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(path, ignored);
    }
  } cleanup{root};
  // Race the first WAL transition on a new index, without sharing a session.
  for (int attempt = 0; attempt < 8; ++attempt) {
    const auto dir = root / ("parallel-" + std::to_string(attempt));
    fs::create_directories(dir);
    FileBatchStore store(dir);
    std::latch start(1);
    auto open = [&] {
      start.wait();
      store.RememberSources({});
    };
    auto first = std::async(std::launch::async, open);
    start.count_down();
    open();
    first.get();
  }
  std::ofstream(root / "source/a") << "audio";
  std::ofstream(root / "source/empty");
  std::vector<BatchFile> files{
      {root / "source/a", "training/artifacts/v2/a/audio",
       naim::ComputeSha256Hex("audio"), 5},
      {root / "source/empty", "training/artifacts/v2/a/empty",
       naim::ComputeSha256Hex(""), 0}};
  if (std::getenv("NAIM_TEST_TRANSFER_BENCHMARK")) {
    // Exercise both download limits together. Match the former HTTP body
    // staging on both sides, including directory and checksum checks.
    const std::string sample(128 * 1024, 'x');
    const auto sha = naim::ComputeSha256Hex(sample);
    const auto source = root / "source/block";
    std::ofstream(source, std::ios::binary).write(sample.data(), sample.size());
    std::vector<BatchFile> send, receive;
    for (int i = 0; i < 256; ++i) {
      const auto name = std::to_string(i);
      send.push_back({source, name, sha, sample.size()});
      receive.push_back({root / "extracted" / name, name, sha, sample.size()});
    }
    const auto outgoing = root / "outgoing.tar";
    const auto incoming = root / "incoming.tar";
    for (const bool memory : {false, true, true, false, false, true}) {
      const auto start = std::chrono::steady_clock::now();
      if (memory) {
        UnpackDownloadBatch(PackDownloadBatch(send), receive);
      } else {
        WriteBatchArchive(send, outgoing);
        std::ifstream saved(outgoing, std::ios::binary);
        const std::string wire((std::istreambuf_iterator<char>(saved)), {});
        std::ofstream(incoming, std::ios::binary).write(wire.data(), wire.size());
        ReadBatchArchive(incoming, receive);
      }
      const auto elapsed = std::chrono::steady_clock::now() - start;
      std::cout << "download " << (memory ? "memory" : "staged")
                << " files=256 MiB=32 ms="
                << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
                << std::endl;
    }
  }
  {
    const std::string large(2 * 1024 * 1024, 'b');
    const auto source = root / "source/large";
    std::ofstream(source, std::ios::binary).write(large.data(), large.size());
    const std::vector<BatchFile> send{
        files.front(), {source, "training/second", naim::ComputeSha256Hex(large), large.size()}};
    const auto body = PackDownloadBatch(send);
    auto receive = send;
    const auto folder = root / "retry";
    receive.front().source = folder / "first";
    receive.back().source = folder / "second";
    bool interrupted = false;
    Reject([&] {
      UnpackDownloadBatch(body, receive, [&] {
        if (!fs::exists(receive.front().source)) return;
        for (const auto &entry : fs::directory_iterator(folder)) {
          if (entry.path() != receive.front().source && entry.file_size() > 0) {
            interrupted = true;
            throw std::runtime_error("cancel the second file");
          }
        }
      });
    }, "The partial download was not interrupted.");
    Expect(interrupted && naim::ComputeFileSha256Hex(receive.front().source.string()) ==
                              send.front().sha256 &&
               std::distance(fs::directory_iterator(folder), fs::directory_iterator{}) == 1,
           "A cancellation lost a checked member or left a partial member.");
    UnpackDownloadBatch(body, receive);
    Expect(naim::ComputeFileSha256Hex(receive.back().source.string()) == send.back().sha256,
           "Retry on the same cache paths failed.");
  }
  const auto manifest = BatchManifest(files);
  const auto id = naim::ComputeSha256Hex(manifest.dump());
  const auto archive = root / "batch.tar";
  WriteBatchArchive(files, archive);
  std::ifstream input(archive, std::ios::binary);
  const std::string bytes((std::istreambuf_iterator<char>(input)), {});
  {
    auto output = files;
    output[0].source = root / "download/data";
    output[1].source = root / "download/empty";
    const auto body = PackDownloadBatch(files);
    UnpackDownloadBatch(body, output);
    Expect(naim::ComputeFileSha256Hex(output.front().source.string()) == files.front().sha256 &&
               fs::file_size(output.back().source) == 0,
           "Memory batch changed a file or lost an empty file.");
    UnpackDownloadBatch(bytes, output);
    const auto wire = root / "wire.tar";
    std::ofstream(wire, std::ios::binary).write(body.data(), body.size());
    ReadBatchArchive(wire, output);
    Reject([&] { UnpackDownloadBatch(std::string_view(body).substr(0, 512), output); },
           "A truncated download was accepted.");
    auto changed = body;
    changed.at(512) ^= 1;
    Reject([&] { UnpackDownloadBatch(changed, output); },
           "The memory reader skipped a checksum.");
    Reject([&] { UnpackDownloadBatch(body, output, [] { throw std::runtime_error("stop"); }); },
           "A cancelled batch was unpacked.");
    Expect(naim::ComputeFileSha256Hex(output.front().source.string()) == files.front().sha256,
           "A rejected archive changed a previously checked file.");
    auto oversized = files;
    oversized[0].size_bytes = 32ULL * 1024 * 1024 + 1;
    Reject([&] { PackDownloadBatch(oversized); }, "Oversized download payload accepted.");
    Reject([&] { UnpackDownloadBatch(body, oversized); }, "Oversized file accepted.");
    Reject([&] { PackDownloadBatch(std::vector<BatchFile>(257, files[1])); },
           "Too many download entries accepted.");
  }
  {
    FileBatchStore store(root / "storage");
    auto state = store.Prepare(manifest);
    Expect(state["missing"].size() == 2,
           "A fresh batch did not list both files.");
    Expect(store.Write(id, 0, bytes.substr(0, 100))["next_offset"] == 100,
           "The first chunk offset changed.");
    Expect(store.Write(id, 0, bytes.substr(0, 100))["next_offset"] == 100,
           "A repeated chunk was not idempotent.");
    Reject([&] { store.Write(id, 0, std::string(100, 'x')); },
           "A changed repeated chunk was accepted.");
    Reject([&] { store.Write(id, 200, "gap"); },
           "A sparse batch upload was accepted.");
    Reject([&] { store.Complete(id); }, "An incomplete batch was committed.");
  }
  {
    FileBatchStore restarted(root / "storage");
    Expect(restarted.Prepare(manifest)["next_offset"] == 100,
           "A worker restart discarded checked partial bytes.");
    restarted.Write(id, 100, bytes.substr(100));
    const auto receipt = restarted.Complete(id);
    Expect(receipt["files_done"] == 2 &&
               fs::file_size(root / "storage/training/artifacts/v2/a/empty") ==
                   0,
           "The completed batch lost its empty file.");
    Expect(!fs::exists(root / "storage/.naim-transfers/sessions" / id /
                       "payload.tar"),
           "A completed batch retained its temporary archive.");
    Expect(restarted.Complete(id) == receipt,
           "A lost final acknowledgement could not be retried.");
    Expect(restarted.Prepare(manifest)["status"] == "already_exists",
           "A repeat publication did not reuse its checked files.");
    auto other = files;
    other[0].relative_path = "training/artifacts/v2/b/audio";
    other.resize(1);
    Expect(restarted.Prepare(BatchManifest(other))["reused_files"] == 1,
           "The content index did not reuse identical bytes across versions.");
    Expect(fs::equivalent(root / "storage/training/artifacts/v2/a/audio",
                          root / "storage/training/artifacts/v2/b/audio"),
           "Same-filesystem reuse copied the payload.");
    std::ofstream(root / "storage/training/artifacts/v2/a/audio") << "wrong";
    Reject([&] { restarted.Prepare(manifest); },
           "A changed stored file passed content verification.");
  }
  {
    const auto storage = root / "publication-retry";
    fs::create_directories(storage);
    FileBatchStore store(storage);
    store.Prepare(manifest);
    store.Write(id, 0, bytes);
    const auto checked = storage / files[0].relative_path;
    const auto conflict = storage / files[1].relative_path;
    fs::create_directories(conflict.parent_path());
    std::ofstream(conflict) << "unrelated file";
    Reject([&] { store.Complete(id); },
           "Batch publication overwrote a conflicting file.");
    Expect(naim::ComputeFileSha256Hex(checked.string()) == files[0].sha256 &&
               fs::file_size(conflict) == 14,
           "A failed publication changed an existing destination.");
    Expect(fs::exists(storage / ".naim-transfers/sessions" / id / "payload.tar"),
           "A failed publication discarded the retained archive.");
    fs::remove(conflict);
    Expect(store.Complete(id)["files_done"] == 2 &&
               fs::file_size(conflict) == 0,
           "Retry did not complete a partially published batch.");
  }
  auto invalid = manifest;
  invalid["files"][0]["relative_path"] = "../escape";
  Reject([&] { ValidateBatchManifest(invalid); },
         "A batch path escaped its storage root.");
  invalid = manifest;
  invalid["files"].push_back(invalid["files"][0]);
  Reject([&] { ValidateBatchManifest(invalid); },
         "Duplicate batch destinations were accepted.");
  invalid = manifest;
  invalid["files"][0]["size_bytes"] = -1;
  Reject([&] { ValidateBatchManifest(invalid); },
         "A negative batch size was accepted.");
  {
    fs::create_directories(root / "native-storage/native");
    std::ofstream(root / "native-storage/native/audio") << "audio";
    const Json marker{{"files",
                       {{{"path", "audio"},
                         {"sha256", naim::ComputeSha256Hex("audio")},
                         {"size_bytes", 5}}}}};
    {
      std::ofstream out(root / "native-storage/native/dataset-version.json");
      out << marker.dump();
    }
    const Json hint{{"relative_root", "native"},
                    {"marker", "dataset-version.json"},
                    {"manifest_sha256", naim::ComputeSha256Hex(marker.dump())}};
    FileBatchStore store(root / "native-storage");
    auto one = files;
    one.resize(1);
    Expect(store.Prepare(BatchManifest(one),
                         Json::array({hint}))["reused_files"] == 1,
           "A pinned native dataset was uploaded again.");
    fs::create_directory_symlink(root / "source", root / "native-storage/link");
    one[0].relative_path = "link/stolen";
    Reject([&] { store.Prepare(BatchManifest(one)); },
           "A symlink destination escaped storage.");
    one[0].relative_path = "training/artifacts/unused";
    const auto state = store.Prepare(BatchManifest(one));
    store.Cancel(state["batch_id"]);
    Reject([&] { store.Complete(state["batch_id"]); },
           "A cancelled batch could still be completed.");
  }
  {
    fs::create_directories(root / "cache-storage/native");
    std::ofstream(root / "cache-storage/native/tensor") << "features";
    const Json cache_files =
        Json::array({{{"path", "tensor"},
                      {"sha256", naim::ComputeSha256Hex("features")},
                      {"size_bytes", 8}}});
    const Json marker{{"complete", true},
                      {"files", cache_files},
                      {"unrelated_metadata", "not an identity field"}};
    const Json constraints{{"complete", true}, {"files", cache_files}};
    std::ofstream(root / "cache-storage/native/feature-cache.json")
        << marker.dump();
    Json hint{{"source_path", (root / "cache-storage/native").string()},
              {"marker", "feature-cache.json"},
              {"manifest_sha256", ""},
              {"constraint_keys", {"complete", "files"}},
              {"constraint_sha256", std::string(64, '0')}};
    const auto metadata =
        BatchManifest({{root / "unused", "training/artifacts/cache/tensor",
                        naim::ComputeSha256Hex("features"), 8}});
    FileBatchStore store(root / "cache-storage");
    Expect(store.Prepare(metadata, Json::array({hint}))["missing"].size() == 1,
           "Changed native constraints were reused.");
    hint["constraint_sha256"] = naim::ComputeSha256Hex(constraints.dump());
    Expect(store.Prepare(metadata, Json::array({hint}))["reused_files"] == 1,
           "A checked native feature cache was copied again.");
  }
  {
    auto large = files;
    large.resize(1);
    large.front().size_bytes = 2ULL * 1024 * 1024 * 1024;
    ValidateBatchManifest(BatchManifest(large));
    Reject([&] { WriteBatchArchive(large, root / "too-large.tar"); },
           "A large file entered a temporary batch archive.");
    Expect(!fs::exists(root / "too-large.tar"),
           "A large-file check allocated a temporary archive.");
  }
  {
    const auto malicious = root / "link.tar";
    auto *writer = archive_write_new();
    archive_write_set_format_ustar(writer);
    archive_write_open_filename(writer, malicious.string().c_str());
    auto *entry = archive_entry_new();
    archive_entry_set_pathname(entry, "0");
    archive_entry_set_filetype(entry, AE_IFLNK);
    archive_entry_set_symlink(entry, "../outside");
    archive_entry_set_size(entry, 0);
    archive_write_header(writer, entry);
    archive_entry_free(entry);
    archive_write_close(writer);
    archive_write_free(writer);
    auto extraction = files;
    extraction.resize(1);
    extraction.front().source = root / "unsafe-target";
    Reject([&] { ReadBatchArchive(malicious, extraction); },
           "A TAR symbolic link was extracted.");
    std::ifstream link_input(malicious, std::ios::binary);
    const std::string link_body((std::istreambuf_iterator<char>(link_input)), {});
    Reject([&] { UnpackDownloadBatch(link_body, extraction); },
           "The memory reader extracted a link.");
    Expect(!fs::exists(root / "unsafe-target"),
           "An unsafe TAR entry created a destination.");
  }
  {
    fs::create_directories(root / "remember-storage/output");
    std::ofstream(root / "remember-storage/output/data") << "measured";
    FileBatchStore store(root / "remember-storage");
    store.RememberSources({{root / "remember-storage/output/data", "unused",
                            naim::ComputeSha256Hex("measured"), 8}});
    const auto target =
        BatchManifest({{root / "unused", "training/artifacts/input/data",
                        naim::ComputeSha256Hex("measured"), 8}});
    Expect(store.Prepare(target)["reused_files"] == 1,
           "Measured local outputs were downloaded again.");
    fs::remove(root / "remember-storage/training/artifacts/input/data");
    std::ofstream(root / "remember-storage/output/data") << "changed!";
    Expect(store.Prepare(target)["missing"].size() == 1,
           "A measured local hint bypassed content verification.");
    auto outside = Json::array({{{"source_path", "/unrelated/path"},
                                 {"marker", "dataset-version.json"},
                                 {"manifest_sha256", std::string(64, '0')}}});
    Expect(store.Prepare(target, outside)["missing"].size() == 1,
           "An unrelated native hint changed the requested content.");
  }
  // A corrupt archive must not expose even its first destination file.
  {
    fs::create_directories(root / "bad-storage");
    FileBatchStore store(root / "bad-storage");
    store.Prepare(manifest);
    auto damaged = bytes;
    damaged[512] ^= 1;
    store.Write(id, 0, damaged);
    Reject([&] { store.Complete(id); }, "A damaged batch was committed.");
    Expect(!fs::exists(root / "bad-storage/training/artifacts/v2/a/audio"),
           "A damaged batch exposed an unchecked file.");
  }
  return 0;
}
