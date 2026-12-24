#include "naim/host/app/hostd_app_assignment_support.h"
#include "naim/host/app/hostd_training_artifact_publication.h"
#include "naim/host/app/hostd_training_file_cache.h"
#include "naim/host/backend/local_db_hostd_backend.h"
#include "naim/runtime/training_publication_control.h"
#include "naim/security/crypto_utils.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <fstream>
#include <map>
#include <stdexcept>
#include <sys/resource.h>
#include <thread>
#include <vector>

int hostd_training_artifact_publication_tests() {
  using Json = nlohmann::json;
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-file-publication-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto output = root / "storage" / "job";
  std::filesystem::create_directories(output / "model");
  std::filesystem::create_directories(output / "manifests");
  const auto check = [](bool value, const char *message) {
    if (!value)
      throw std::runtime_error(message);
  };
  try {
    {
      std::ofstream data(output / "model" / "weights.bin");
      data << "model";
    }
    {
      std::ofstream empty(output / "model" / "empty.txt");
    }
    const auto id = std::string(64, 'a');
    const Json document = {
        {"artifact_contract_version", 2},
        {"kind", "model"},
        {"format", "fixture-v2"},
        {"sha256", id},
        {"dependencies", Json::array()},
        {"files", Json::array({{{"path", "weights.bin"},
                                {"size_bytes", 5},
                                {"sha256", naim::ComputeSha256Hex("model")}},
                               {{"path", "empty.txt"},
                                {"size_bytes", 0},
                                {"sha256", naim::ComputeSha256Hex("")}}})}};
    const auto bytes = document.dump();
    {
      std::ofstream manifest(output / "manifests" / "model.json");
      manifest << bytes;
    }
    const Json descriptor = {
        {"artifact_contract_version", 2},
        {"kind", "model"},
        {"format", "fixture-v2"},
        {"sha256", id},
        {"dependencies", Json::array()},
        {"file_count", 2},
        {"size_bytes", 5},
        {"path", (output / "model").string()},
        {"manifest_path", (output / "manifests" / "model.json").string()},
        {"manifest_sha256", naim::ComputeSha256Hex(bytes)}};
    const Json job = {
        {"output_root", output.string()},
        {"_training_path_context",
         {{"storage_root", (root / "storage").string()},
          {"state_root", (root / "private").string()},
          {"private_key_path", (root / "private" / "node.key").string()}}}};
    std::filesystem::copy(output / "model", output / "alias",
                          std::filesystem::copy_options::recursive);
    auto alias = descriptor;
    alias["path"] = (output / "alias").string();
    Json report = {{"outputs", {{"model", descriptor}, {"alias", alias}}}};
    std::map<std::string, std::string> uploaded;
    std::vector<std::string> order;
    const auto publish = [&](const std::filesystem::path &source,
                             const std::string &relative,
                             const std::string &sha, std::uintmax_t size) {
      std::ifstream input(source, std::ios::binary);
      const std::string data((std::istreambuf_iterator<char>(input)), {});
      check(data.size() == size && naim::ComputeSha256Hex(data) == sha,
            "publication did not preserve measured bytes and their checksum");
      const auto [_, inserted] = uploaded.emplace(relative, data);
      order.push_back(relative);
      check(inserted, "the same content file was transferred twice");
    };
    naim::hostd::PublishTrainingArtifactFiles(job, "store01", report, publish);
    check(uploaded.size() == 3 &&
              report.at("storage_publication").at("status") == "verified" &&
              report.at("outputs")
                      .at("model")
                      .at("storage_publication")
                      .at("payload_relative_path") ==
                  "training/artifacts/v2/" + id + "/payload",
          "a model did not retain file publication metadata without a TAR "
          "archive");
    const auto manifest_target = "training/artifacts/manifests/" +
                                 naim::ComputeSha256Hex(bytes) + ".json";
    check(uploaded.at(manifest_target) == bytes &&
              order.back() == manifest_target,
          "the checked manifest was not published last by its own checksum");
    auto checked = Json{{"outputs", {{"model", descriptor}, {"alias", alias}}}};
    int batches = 0;
    naim::hostd::PublishTrainingArtifactFiles(
        job, "store01", checked,
        [](const auto &, const auto &, const auto &, auto) {
          throw std::runtime_error("Verification must not upload payloads.");
        },
        [&](const std::vector<naim::hostd::TrainingStorageFile> &files) {
          ++batches;
          check(files.size() == 3,
                "batch verification lost or duplicated files");
          for (const auto &file : files) {
            const auto expected = uploaded.at(file.relative_path);
            check(file.size_bytes == expected.size() &&
                      file.sha256 == naim::ComputeSha256Hex(expected),
                  "batch verification changed the checked manifest binding");
          }
        });
    check(batches == 1 &&
              checked.at("storage_publication").at("status") == "verified",
          "batch verification did not preserve deduplication and publication");
    auto interrupted = Json{{"outputs", {{"model", descriptor}}}};
    bool failed_verification = false;
    try {
      naim::hostd::PublishTrainingArtifactFiles(
          job, "store01", interrupted, publish, [](const auto &) {
            throw std::runtime_error("Canonical checksum changed.");
          });
    } catch (const std::runtime_error &) {
      failed_verification = true;
    }
    check(failed_verification &&
              interrupted.at("storage_publication").at("status") ==
                  "publishing" &&
              !interrupted.at("outputs").at("model").contains(
                  "storage_publication"),
          "a failed batch verification became a successful publication");
    const auto local = [&](const auto &source, const auto &relative,
                           const auto &sha, auto size) {
      naim::hostd::PublishTrainingFileLocally(job, source, relative, sha, size);
    };
    auto linked = Json{{"outputs", {{"model", descriptor}}}};
    naim::hostd::PublishTrainingArtifactFiles(job, "store01", linked, local);
    const auto canonical =
        root / "storage" / "training/artifacts/v2" / id / "payload/weights.bin";
    check(std::filesystem::equivalent(canonical, output / "model/weights.bin"),
          "same-node publication copied payload bytes instead of linking them");
    std::uintmax_t hash_progress = 0;
    naim::hostd::PublishTrainingFileLocally(
        job, output / "model/weights.bin",
        canonical.lexically_relative(root / "storage").generic_string(),
        naim::ComputeSha256Hex("model"), 5,
        [&](std::uintmax_t done) { hash_progress = done; });
    check(hash_progress == 5,
          "local file verification did not report byte progress");
    bool hash_interrupted = false;
    try {
      naim::hostd::PublishTrainingFileLocally(
          job, output / "model/weights.bin",
          canonical.lexically_relative(root / "storage").generic_string(),
          naim::ComputeSha256Hex("model"), 5, [](std::uintmax_t done) {
            if (done)
              throw std::runtime_error("fixture hash stopped");
          });
    } catch (const std::runtime_error &error) {
      hash_interrupted = std::string(error.what()) == "fixture hash stopped";
    }
    check(hash_interrupted, "hash cancellation did not reach the caller");
    naim::hostd::PublishTrainingArtifactFiles(job, "store01", linked, local);
    {
      std::ofstream changed(canonical);
      changed << "other";
    }
    bool corrupt_rejected = false;
    try {
      naim::hostd::PublishTrainingArtifactFiles(job, "store01", linked, local);
    } catch (const std::exception &) {
      corrupt_rejected = true;
    }
    check(corrupt_rejected,
          "an existing canonical file with changed bytes was accepted");
    {
      std::ofstream restored(canonical);
      restored << "model";
    }
    auto consumer = job;
    const auto consumer_root = root / "storage" / "consumer";
    consumer["output_root"] = consumer_root.string();
    const auto target_root = consumer_root / "inputs" / id;
    auto incoming = report.at("outputs").at("model");
    incoming["transfer"] = {{"type", "files-v2"},
                            {"target_root", target_root.string()}};
    consumer["training_config"] = {
        {"executor_inputs", {{"model", incoming}}},
        {"executor_files",
         Json::array(
             {{{"storage_node_name", "store01"},
               {"sha256", id},
               {"manifest_sha256", descriptor.at("manifest_sha256")},
               {"manifest_source_path",
                (root / "storage" / manifest_target).string()},
               {"payload_source_path", canonical.parent_path().string()},
               {"payload_kind", "directory"},
               {"target_root", target_root.string()}}})}};
    int downloads = 0;
    naim::hostd::MaterializeTrainingArtifactFiles(
        consumer, "compute",
        [&](const auto &node, const auto &source, const auto &target,
            const auto &sha) {
          check(node == "store01",
                "the input selected an unregistered source");
          ++downloads;
          std::filesystem::copy_file(
              source, target,
              std::filesystem::copy_options::overwrite_existing);
          check(naim::ComputeFileSha256Hex(target.string()) == sha,
                "input bytes changed in transport");
        });
    const auto &prepared =
        consumer.at("training_config").at("executor_inputs").at("model");
    check(downloads == 2 && prepared.at("node_name") == "compute" &&
              prepared.at("path") == (target_root / "payload").string() &&
              !prepared.contains("transfer") &&
              std::filesystem::is_regular_file(target_root /
                                               "payload/empty.txt") &&
              std::filesystem::file_size(target_root / "payload/empty.txt") ==
                  0,
          "manifest-first acquisition did not restore a compact checked local "
          "copy");
    auto repeated = consumer;
    const auto repeated_root = root / "storage/repeated-consumer";
    repeated["output_root"] = repeated_root.string();
    repeated["training_config"]["executor_files"][0]["target_root"] =
        (repeated_root / "inputs" / id).string();
    repeated["training_config"]["executor_inputs"]["model"] = incoming;
    repeated["training_config"]["executor_inputs"]["model"]["transfer"]
            ["target_root"] = (repeated_root / "inputs" / id).string();
    int repeated_payload_downloads = 0;
    naim::hostd::MaterializeTrainingArtifactFiles(
        repeated, "compute",
        [&](const auto &, const auto &source, const auto &target,
            const auto &sha) {
          if (source.filename() !=
              std::filesystem::path(manifest_target).filename())
            ++repeated_payload_downloads;
          std::filesystem::copy_file(
              source, target,
              std::filesystem::copy_options::overwrite_existing);
          check(naim::ComputeFileSha256Hex(target.string()) == sha,
                "cache manifest checksum changed");
        });
    check(
        repeated_payload_downloads == 0 &&
            std::filesystem::equivalent(target_root / "payload/weights.bin",
                                        repeated_root / "inputs" / id /
                                            "payload/weights.bin"),
        "two assignments downloaded or stored the same immutable input twice");
    // A writable runtime output must be a separate copy; only its checked input
    // view shares the cache inode and is mounted read-only.
    const auto cache = root / "storage/training/cache/files" /
                       naim::ComputeSha256Hex("model") / "payload";
    {
      std::ofstream changed(cache);
      changed << "wrong";
    }
    bool corruption_rejected = false;
    try {
      naim::hostd::MaterializeTrainingArtifactFiles(
          repeated, "compute",
          [&](const auto &, const auto &source, const auto &target,
              const auto &) {
            std::filesystem::copy_file(
                source, target,
                std::filesystem::copy_options::overwrite_existing);
          });
    } catch (const std::exception &) {
      corruption_rejected = true;
    }
    check(corruption_rejected, "a changed pinned cache input was accepted");
    {
      std::ofstream restored(cache);
      restored << "model";
    }
    {
      const auto source = root / "storage/parallel-source";
      {
        std::ofstream saved(source);
        saved << "parallel";
      }
      std::atomic<int> transferred{0};
      std::exception_ptr errors[2];
      const auto sha = naim::ComputeSha256Hex("parallel");
      const auto prepare = [&](int index) {
        try {
          auto parallel_job = job;
          const auto directory =
              root / "storage" / ("parallel-" + std::to_string(index));
          parallel_job["output_root"] = directory.string();
          parallel_job["training_config"] = Json::object();
          const std::vector<naim::storage::BatchFile> files{
              {directory / "inputs/payload", source.string(), sha, 8}};
          naim::hostd::AcquireTrainingCachedFiles(
              parallel_job, "store01", files,
              [&](const auto &, const auto &origin, const auto &target,
                  const auto &) {
                ++transferred;
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
                std::filesystem::copy_file(
                    origin, target,
                    std::filesystem::copy_options::overwrite_existing);
              },
              {});
        } catch (...) {
          errors[index] = std::current_exception();
        }
      };
      std::thread first(prepare, 0), second(prepare, 1);
      first.join();
      second.join();
      for (const auto &error : errors)
        if (error)
          std::rethrow_exception(error);
      check(transferred == 1 && std::filesystem::equivalent(
                                    root / "storage/parallel-0/inputs/payload",
                                    root / "storage/parallel-1/inputs/payload"),
            "concurrent consumers did not share one verified input download");
    }
    {
      // Run a file set larger than the worker's free descriptor budget. The
      // limit is restored before other suites run, including when this test
      // throws.
      struct DescriptorLimit {
        struct rlimit saved{};
        DescriptorLimit() {
          if (::getrlimit(RLIMIT_NOFILE, &saved) != 0)
            throw std::runtime_error("Cannot read the test descriptor limit.");
          const auto directory = std::filesystem::is_directory("/proc/self/fd")
                                     ? "/proc/self/fd"
                                     : "/dev/fd";
          const auto used = static_cast<rlim_t>(
              std::distance(std::filesystem::directory_iterator(directory),
                            std::filesystem::directory_iterator{}));
          const struct rlimit limited{
              std::min<rlim_t>(saved.rlim_cur, used + 64), saved.rlim_max};
          if (::setrlimit(RLIMIT_NOFILE, &limited) != 0)
            throw std::runtime_error("Cannot set the test descriptor limit.");
        }
        ~DescriptorLimit() { ::setrlimit(RLIMIT_NOFILE, &saved); }
      } limit;
      auto many_job = job;
      const auto directory = root / "storage/many-file-consumer";
      many_job["output_root"] = directory.string();
      many_job["training_config"] = Json::object();
      const auto sources = root / "storage/many-file-sources";
      std::filesystem::create_directories(sources);
      std::vector<naim::storage::BatchFile> files;
      for (int i = 0; i < 256; ++i) {
        const auto text = "file-descriptor-regression-" + std::to_string(i);
        const auto source = sources / std::to_string(i);
        std::ofstream(source) << text;
        files.push_back({directory / "inputs" / std::to_string(i),
                         source.string(), naim::ComputeSha256Hex(text),
                         text.size()});
      }
      // The same checked file can have more than one assignment view.
      files.push_back({directory / "inputs/alias", files.front().relative_path,
                       files.front().sha256, files.front().size_bytes});
      std::size_t batches = 0, acquired = 0;
      const auto batch = [&](const auto &, const auto &pending) {
        ++batches;
        check(pending.size() < 64,
              "cache locks exceeded the descriptor budget");
        for (const auto &file : pending) {
          ++acquired;
          std::filesystem::copy_file(file.relative_path, file.source);
        }
      };
      const auto acquire = [](const auto &, const auto &, const auto &,
                              const auto &) {
        throw std::runtime_error("Expected checked batch input acquisition.");
      };
      naim::hostd::AcquireTrainingCachedFiles(many_job, "store01", files,
                                              acquire, batch);
      check(acquired == 256 && batches > 1,
            "large input preparation did not use bounded descriptor batches");
      for (const auto &file : files) {
        const auto cached =
            root / "storage/training/cache/files" / file.sha256 / "payload";
        check(std::filesystem::equivalent(cached, file.source),
              "completed batches did not pin every assignment view");
      }
      naim::hostd::AcquireTrainingCachedFiles(many_job, "store01", files,
                                              acquire, batch);
      check(acquired == 256,
            "repeated batches downloaded checked inputs again");
    }
    {
      const auto cache_root = root / "storage/training/cache/files";
      auto retry_job = job;
      const auto workspace = root / "storage/retry-cache";
      retry_job["output_root"] = workspace.string();
      retry_job["training_config"] = Json::object();
      const auto fixture = [&](const std::string &name, const std::string &data,
                               std::uintmax_t size) {
        const auto sha = naim::ComputeSha256Hex(data);
        std::filesystem::create_directories(cache_root / sha);
        return naim::storage::BatchFile{workspace / name, name, sha, size};
      };
      const auto acquire = [](const auto &, const auto &, const auto &,
                              const auto &) {
        throw std::runtime_error("Expected batch input acquisition.");
      };
      const auto run = [&](const naim::storage::BatchFile &file,
                           const naim::hostd::TrainingBatchAcquirer &batch) {
        naim::hostd::AcquireTrainingCachedFiles(retry_job, "store01",
                                              {file}, acquire, batch);
      };

      const auto small = fixture("small", "fresh", 5);
      const auto small_partial = cache_root / small.sha256 / "payload.partial";
      std::ofstream(small_partial) << "wrong";
      int downloaded = 0;
      run(small, [&](const auto &, const auto &pending) {
        check(pending.size() == 1 && pending.front().source == small_partial &&
                  !std::filesystem::exists(small_partial),
              "a failed small download was kept for the new batch");
        std::ofstream(small_partial) << "fresh";
        ++downloaded;
      });
      check(downloaded == 1 &&
                std::filesystem::equivalent(small.source, cache_root / small.sha256 / "payload"),
            "retry did not publish the checked cache file");

      const auto complete = fixture("complete", "complete", 8);
      const auto complete_partial = cache_root / complete.sha256 / "payload.partial";
      std::ofstream(complete_partial) << "complete";
      run(complete, [](const auto &, const auto &) {
        throw std::runtime_error("A verified partial download was fetched again.");
      });
      check(std::filesystem::equivalent(complete.source, cache_root / complete.sha256 / "payload"),
            "a verified partial download was not preserved");

      // Force the low-space branch without filling the disk. Stop at the
      // first wait and verify that the checked partial needs no extra bytes.
      const auto recovered = fixture("low-space", "saved", 5);
      const auto recovered_dir = cache_root / recovered.sha256;
      std::ofstream(recovered_dir / "payload.partial") << "saved";
      const auto reserve = std::filesystem::space(cache_root).capacity + 1;
      auto limited = retry_job;
      limited["training_config"]["storage_reserve_bytes"] = reserve;
      std::uintmax_t waiting_for = 0;
      try {
        naim::hostd::AcquireTrainingCachedFiles(
            limited, "store01", {recovered}, acquire,
            [&](const auto &, const auto &) { ++downloaded; }, [] { return true; },
            [&](std::uintmax_t, std::uintmax_t needed) {
              waiting_for = needed;
              throw std::runtime_error("End the low-space check.");
            });
      } catch (const std::runtime_error &) {
        check(waiting_for == reserve, "storage wait charged for a checked partial");
      }
      check(waiting_for == reserve && downloaded == 1 &&
                std::filesystem::is_regular_file(recovered_dir / "payload"),
            "low-space recovery did not keep the verified file");

      const auto pinned = fixture("pinned", "right", 5);
      const auto pinned_partial = cache_root / pinned.sha256 / "payload.partial";
      const auto pinned_target = root / "storage/pinned-source";
      std::ofstream(pinned_target) << "wrong";
      std::filesystem::create_hard_link(pinned_target, pinned_partial);
      bool rejected = false;
      try {
        run(pinned, [&](const auto &, const auto &) { ++downloaded; });
      } catch (const std::exception &) {
        rejected = true;
      }
      check(rejected && downloaded == 1 &&
                std::filesystem::equivalent(pinned_partial, pinned_target) &&
                naim::ComputeFileSha256Hex(pinned_target.string()) ==
                    naim::ComputeSha256Hex("wrong"),
            "retry modified an invalid partial file with another hard link");
      std::filesystem::remove(pinned_partial);
      std::filesystem::create_symlink(pinned_target, pinned_partial);
      rejected = false;
      try {
        run(pinned, [&](const auto &, const auto &) { ++downloaded; });
      } catch (const std::exception &) {
        rejected = true;
      }
      check(rejected && downloaded == 1 && std::filesystem::is_symlink(pinned_partial),
            "retry followed or removed a symbolic link");

      const auto large = fixture("large", "large", 32ULL * 1024 * 1024 + 1);
      const auto large_partial = cache_root / large.sha256 / "payload.partial";
      const auto resume = cache_root / large.sha256 / "payload.partial.part";
      std::ofstream(large_partial) << "large partial";
      std::ofstream(resume) << "resumable bytes";
      bool attempted_resume = false;
      try {
        run(large, [&](const auto &, const auto &pending) {
          attempted_resume = pending.size() == 1 &&
                           pending.front().source == large_partial &&
                           std::filesystem::file_size(large_partial) == 13 &&
                           std::filesystem::file_size(resume) == 15;
          throw std::runtime_error("Stop the fixture before writing a large file.");
        });
      } catch (const std::exception &) {
        check(attempted_resume, "retry discarded a resumable partial file");
      }
      check(attempted_resume, "large download did not reach the resumable path");
    }
    {
      const auto cache_root = root / "storage/training/cache";
      const auto kept_sha = naim::ComputeSha256Hex("parallel");
      const auto kept_version = naim::ComputeSha256Hex("planned-version");
      std::filesystem::remove(root / "storage/parallel-0/inputs/payload");
      std::filesystem::remove(root / "storage/parallel-1/inputs/payload");
      std::filesystem::create_directories(cache_root / "versions");
      {
        std::ofstream index(cache_root / "versions" / (kept_version + ".json"));
        index << Json{{"sha256", kept_version},
                      {"files", Json::array({{{"path", "payload"},
                                              {"sha256", kept_sha},
                                              {"size_bytes", 8}}})}}
                     .dump();
      }
      const auto unused_sha = naim::ComputeSha256Hex("unused");
      const auto unused_view = root / "storage/unused-view/payload";
      auto cached_job = job;
      cached_job["training_config"] = Json::object();
      naim::hostd::AcquireTrainingCachedFiles(
          cached_job, "store01",
          {{unused_view, "fixture-unused", unused_sha, 6}},
          [](const auto &, const auto &, const auto &target, const auto &) {
            std::ofstream data(target);
            data << "unused";
          },
          {});
      std::filesystem::remove(unused_view);
      auto trim = Json{
          {"cache_trim", true},
          {"node_name", "compute"},
          {"target_free_bytes",
           static_cast<std::uint64_t>(std::filesystem::space(root).capacity)},
          {"keep_versions", Json::array({kept_version})}};
      trim["trim_key"] = naim::ComputeSha256Hex(trim.dump());
      const auto receipt = naim::hostd::TrimTrainingFileCache(
          {{"plan", trim},
           {"_training_path_context", job.at("_training_path_context")}},
          [] { return true; });
      check(receipt.at("complete") == true &&
                !std::filesystem::exists(cache_root / "files" / unused_sha /
                                         "payload") &&
                std::filesystem::exists(cache_root / "files" / kept_sha /
                                        "payload") &&
                std::filesystem::exists(cache),
            "cache pressure did not evict unused data or lost a pending or "
            "pinned input");
      check(receipt.at("removed_files").get<std::uintmax_t>() > 0,
            "a trim receipt did not count its removed files");
      const auto repeated = naim::hostd::TrimTrainingFileCache(
          {{"plan", trim},
           {"_training_path_context", job.at("_training_path_context")}},
          [] { return true; });
      check(repeated.at("complete") == true &&
                repeated.at("removed_files") == 0,
            "a trim without removable files reported an effect");
      const auto partial =
          root / "partial-storage/training/cache/files" / unused_sha;
      std::filesystem::create_directories(partial);
      {
        std::ofstream data(partial / "payload.partial");
        data << std::string(8192, 'x');
      }
      check(naim::hostd::TrainingFileCacheUsage(
                (root / "partial-storage").string())
                    .at("reclaimable_bytes")
                    .get<std::uintmax_t>() > 0,
            "an unfinished download was not counted as reclaimable");
      trim["target_free_bytes"] = std::uint64_t{1};
      bool changed_plan_rejected = false;
      try {
        naim::hostd::TrimTrainingFileCache(
            {{"plan", trim},
             {"_training_path_context", job.at("_training_path_context")}},
            [] { return true; });
      } catch (const std::exception &) {
        changed_plan_rejected = true;
      }
      check(changed_plan_rejected,
            "a changed cache trim target bypassed its Controller identity");
    }
    auto outside_consumer = consumer;
    outside_consumer["training_config"]["executor_files"][0]["target_root"] =
        (root / "private" / "input").string();
    bool outside_rejected = false;
    try {
      naim::hostd::MaterializeTrainingArtifactFiles(
          outside_consumer, "compute",
          [](const auto &, const auto &, const auto &, const auto &) {});
    } catch (const std::exception &) {
      outside_rejected = true;
    }
    check(outside_rejected, "input acquisition wrote outside its assignment");
    const auto native_marker = output / "model/dataset-version.json";
    {
      std::ofstream saved(native_marker);
      saved << bytes;
    }
    {
      std::ofstream extra(output / "model/unrelated.log");
      extra << "exclude";
    }
    auto native_consumer = job;
    const auto native_output = root / "storage/native-consumer";
    native_consumer["output_root"] = native_output.string();
    native_consumer["training_config"] = {
        {"native_source",
         {{"id", "completed-source"},
          {"kind", "dataset"},
          {"format", "fixture-v2"},
          {"source_path", (output / "model").string()},
          {"marker", "dataset-version.json"},
          {"manifest_sha256", naim::ComputeSha256Hex(bytes)}}}};
    naim::hostd::PrepareNativeTrainingArtifactView(native_consumer,
                                                   [] { return true; });
    check(std::filesystem::equivalent(output / "model/weights.bin",
                                      native_output /
                                          "native-source/weights.bin") &&
              std::filesystem::is_regular_file(
                  native_output / "native-source/dataset-version.json") &&
              !std::filesystem::exists(native_output /
                                       "native-source/unrelated.log") &&
              !native_consumer.at("training_config")
                   .at("native_source")
                   .contains("source_path"),
          "native adoption copied files, included unrelated data or kept an "
          "unchecked source binding");
    auto invalid = Json{{"outputs", {{"model", descriptor}}}};
    invalid["outputs"]["model"]["path"] = (root / "private").string();
    bool rejected = false;
    try {
      naim::hostd::PublishTrainingArtifactFiles(job, "store01", invalid,
                                                publish);
    } catch (const std::exception &) {
      rejected = true;
    }
    check(rejected &&
              invalid.at("storage_publication").at("status") != "verified",
          "an ungranted path became a verified publication");
    auto failed = Json{{"outputs", {{"model", descriptor}}}};
    rejected = false;
    try {
      naim::hostd::PublishTrainingArtifactFiles(
          job, "store01", failed,
          [](const auto &, const auto &, const auto &, auto) {
            throw std::runtime_error("transport interrupted");
          });
    } catch (const std::exception &) {
      rejected = true;
    }
    check(rejected &&
              failed.at("storage_publication").at("status") != "verified",
          "an interrupted file transfer reported a complete artifact");
    const auto database = (root / "retry.sqlite").string();
    naim::ControllerStore store(database);
    store.Initialize();
    naim::ModelTrainingJobRecord training;
    training.id = "publication-retry";
    training.node_name = "fixture";
    training.status = "publishing";
    store.UpsertModelTrainingJob(training);
    auto retry_job = job;
    retry_job["job_id"] = training.id;
    retry_job["base_model_path"] = (root / "unavailable-model").string();
    retry_job["dataset_source"] = (root / "unavailable-dataset").string();
    retry_job["training_config"] = {
        {"gpu_ids", Json::array({"0"})},
        {"storage_publication", {{"format", "files-v2"},
                                 {"node_name", training.node_name},
                                 {"relative_root", "blocked-reports"}}}};
    naim::HostAssignment assignment;
    assignment.node_name = training.node_name;
    assignment.plane_name = "training:" + training.id;
    assignment.assignment_type = "model-training-run";
    assignment.desired_state_json = retry_job.dump();
    const int assignment_id = store.EnsureHostAssignment(assignment);
    const auto first = store.ClaimNextHostAssignment(training.node_name);
    check(first && first->id == assignment_id, "claim training publication");
    const auto receipt_dir = output / "reports";
    std::filesystem::create_directories(receipt_dir);
    const auto receipt_path =
        receipt_dir / ("assignment-" + std::to_string(assignment_id) + ".json");
    const Json compute = {{"job_id", training.id},
                          {"assignment_id", assignment_id},
                          {"status", "completed"}, {"gpu_count", 1},
                          {"elapsed_seconds", 45},
                          {"outputs", {{"model", descriptor}}}};
    std::ofstream(receipt_path) << compute.dump();
    const auto blocker = root / "storage/blocked-reports";
    std::ofstream(blocker) << "block report publication";
    naim::hostd::LocalDbHostdBackend backend(database);
    const naim::hostd::NodeAgentSettings settings;
    const naim::hostd::HostdAppAssignmentSupport support("test", settings);
    support.RunModelTrainingJob(retry_job, training.node_name, &backend,
                                assignment_id);
    const auto pending = store.LoadHostAssignment(assignment_id);
    check(pending && pending->status == naim::HostAssignmentStatus::Pending &&
              naim::HasTrainingPublicationProgress(*pending),
          "report publication failure did not retain the result for retry");
    const auto retry = store.ClaimNextHostAssignment(training.node_name);
    check(retry && retry->attempt_count == 2 &&
              naim::HasTrainingPublicationProgress(*retry),
          "reclaim erased saved publication state");
    retry_job["publication_only"] = naim::HasTrainingPublicationProgress(*retry);
    retry_job["publication_attempt"] = retry->attempt_count;
    const auto backup_receipt = receipt_dir / "retained-compute.json";
    std::filesystem::rename(receipt_path, backup_receipt);
    bool missing_rejected = false;
    try {
      support.RunModelTrainingJob(retry_job, training.node_name, &backend,
                                  assignment_id);
    } catch (const std::runtime_error &error) {
      missing_rejected =
          std::string(error.what()).find("retained training result is missing") !=
          std::string::npos;
    }
    check(missing_rejected, "a missing compute receipt fell through to GPU work");
    std::filesystem::rename(backup_receipt, receipt_path);
    std::filesystem::remove(blocker);
    support.RunModelTrainingJob(retry_job, training.node_name, &backend,
                                assignment_id);
    const auto completed = store.LoadHostAssignment(assignment_id);
    check(completed && completed->status == naim::HostAssignmentStatus::Applied,
          "retained result did not publish without a training container");
    const auto result =
        Json::parse(completed->progress_json).at("report");
    const auto &publication = result.at("storage_publication");
    const auto canonical_report =
        root / "storage" / publication.at("report_relative_path").get<std::string>();
    check(publication.at("status") == "verified" &&
              result.at("gpu_count") == 1 && result.at("elapsed_seconds") == 45 &&
              std::filesystem::is_regular_file(canonical_report) &&
              naim::ComputeFileSha256Hex(receipt_path.string()) ==
                  naim::ComputeSha256Hex(compute.dump()),
          "publication retry changed the compute result or lost its report");
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
  return 0;
}
