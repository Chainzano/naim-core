#include "naim/host/state_apply/hostd_training_storage.h"

#include <chrono>
#include <fstream>

int hostd_training_storage_tests() {
  namespace fs = std::filesystem;
  using Json = nlohmann::json;
  const auto check = [](bool passed, const char *message) {
    if (!passed)
      throw std::runtime_error(message);
  };
  {
    std::uintmax_t free = 40, observations = 0;
    bool reported = false;
    naim::hostd::WaitForTrainingStorageSpace(
        64,
        [&] {
          ++observations;
          return free;
        },
        [] { return true; },
        [&](auto available, auto required) {
          check(available == 40 && required == 64,
                "the wait lost the available and required capacity");
          reported = true;
          free = 64; // An independent checked release completes.
        },
        std::chrono::milliseconds(1));
    check(reported && observations == 2,
          "a storage wait did not continue after space became available");
    bool stopped = false, may_continue = true;
    try {
      naim::hostd::WaitForTrainingStorageSpace(
          64, [] { return 40; }, [&] { return may_continue; },
          [&](auto, auto) { may_continue = false; },
          std::chrono::milliseconds(1));
    } catch (const std::runtime_error &error) {
      stopped = std::string(error.what()) ==
                "Training stopped while waiting for storage.";
    }
    check(stopped, "Stop did not interrupt an active storage wait");
    naim::hostd::WaitForTrainingStorageSpace(
        64, [] { return 64; }, [] { return true; },
        [&](auto, auto) { throw std::runtime_error("reported a false wait"); },
        std::chrono::milliseconds(1));
  }
  const auto root =
      fs::temp_directory_path() /
      ("naim-storage-list-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root / "storage/data");
  fs::create_directories(root / "outside");
  try {
    const auto cache = root / "dataset-cache";
    const auto prepared = cache / "prepared";
    const auto marker = prepared / "dataset-version.json";
    const std::string contents = "{\"version\":\"one\"}";
    const auto version = naim::ComputeSha256Hex(contents);
    check(!naim::hostd::HasPreparedTrainingDataset(cache, version),
          "an absent dataset suppressed its archive transfer");
    fs::create_directories(prepared);
    std::ofstream(marker) << contents;
    check(naim::hostd::HasPreparedTrainingDataset(cache, version),
          "a prepared version required a redundant archive transfer");
    std::ofstream(marker) << "{}";
    bool changed = false;
    try {
      naim::hostd::HasPreparedTrainingDataset(cache, version);
    } catch (const std::runtime_error &) {
      changed = true;
    }
    check(changed, "a changed prepared version bypassed its identity check");
    fs::remove(marker);
    std::ofstream(root / "outside/manifest.json") << contents;
    fs::create_symlink(root / "outside/manifest.json", marker);
    bool linked = false;
    try {
      naim::hostd::HasPreparedTrainingDataset(cache, version);
    } catch (const std::runtime_error &) {
      linked = true;
    }
    check(linked, "a linked prepared manifest bypassed its identity check");
    for (int index = 0; index < 205; ++index)
      std::ofstream(root / "storage/data" /
                    ("file-" + std::to_string(1000 + index) + ".jsonl"))
          << "private content";
    std::ofstream(root / "storage/data/.private") << "hidden";
    fs::create_directory_symlink(root / "outside", root / "storage/escape");
    const auto first = naim::hostd::ListTrainingStorage(
        (root / "storage").string(), {{"relative_path", "data"}});
    check(first.at("entries").size() == 200 && first.at("more").get<bool>(),
          "storage paging limit was not applied");
    const auto second = naim::hostd::ListTrainingStorage(
        (root / "storage").string(),
        {{"relative_path", "data"}, {"cursor", first.at("next_cursor")}});
    check(second.at("entries").size() == 5 && !second.at("more").get<bool>(),
          "storage cursor lost or repeated files");
    check(first.dump().find("private content") == std::string::npos &&
              first.dump().find(".private") == std::string::npos,
          "storage listing exposed hidden files or file contents");
    for (const auto &location : {"../outside", "escape", "/etc"}) {
      bool rejected = false;
      try {
        naim::hostd::ListTrainingStorage((root / "storage").string(),
                                         {{"relative_path", location}});
      } catch (const std::exception &) {
        rejected = true;
      }
      check(rejected, "storage traversal or symlink escape was accepted");
    }
  } catch (...) {
    fs::remove_all(root);
    throw;
  }
  fs::remove_all(root);
  return 0;
}
