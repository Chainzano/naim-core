#include "naim/control/training/training_native_artifacts.h"
#include "naim/security/crypto_utils.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
bool Digest(const std::string &value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}
Json Report(ControllerStore &store, const ModelTrainingJobRecord &job) {
  std::optional<HostAssignment> latest;
  for (const auto &assignment : store.LoadHostAssignments(
           job.node_name, std::nullopt, "training:" + job.id))
    if (assignment.assignment_type == "model-training-run" &&
        (!latest || assignment.id > latest->id))
      latest = assignment;
  if (!latest || latest->status != HostAssignmentStatus::Applied)
    return Json::object();
  const auto progress = Json::parse(latest->progress_json, nullptr, false);
  const auto report = progress.is_object()
                          ? progress.value("report", Json::object())
                          : Json::object();
  if (!report.is_object() || report.value("job_id", std::string{}) != job.id ||
      report.value("assignment_id", -1) != latest->id ||
      (report.value("status", std::string{}) != "completed" &&
       report.value("status", std::string{}) != "stopped"))
    return Json::object();
  return report;
}
} // namespace

Json TrainingNativeArtifactSources(ControllerStore &store,
                                   const std::string &node,
                                   bool include_caches) {
  std::map<std::string, Json> sources;
  const auto add = [&](const std::string &node, const std::string &path,
                       const std::string &name, const std::string &kind,
                       const std::string &format, const std::string &marker,
                       const std::string &sha, const Json &constraints,
                       bool prepared_cache = false) {
    const auto source = std::filesystem::path(path);
    const auto host = store.LoadRegisteredHost(node);
    if (!host || host->registration_state != "registered" ||
        !source.is_absolute() || source == "/" ||
        source.lexically_normal() != source ||
        (!Digest(sha) && (!constraints.is_object() || constraints.empty())))
      return;
    const auto id =
        "native-copy:" +
        naim::ComputeSha256Hex(node + "\n" + path + "\n" + marker + "\n" + sha +
                               "\n" + constraints.dump());
    sources.try_emplace(id,
                        Json{{"id", id},
                             {"name", name},
                             {"node_name", node},
                             {"connected", host->session_state == "connected"},
                             {"kind", kind},
                             {"format", format},
                             {"source_path", path},
                             {"marker", marker},
                             {"manifest_sha256", sha},
                             {"prepared_cache", prepared_cache},
                             {"manifest_constraints", constraints}});
  };
  const auto dataset = [&](const std::string &node, const std::string &path,
                           const Json &reference, const std::string &name,
                           bool mixture, bool text = false,
                           bool prepared_cache = false) {
    if (!reference.is_object())
      return;
    const auto sha = reference.value("manifest_sha256", std::string{});
    if (!Digest(sha))
      return;
    add(node, path, name, "dataset",
        text      ? "naim-text-dataset-v1"
        : mixture ? "naim-speech-mixture-v1"
                  : "naim-speech-dataset-v1",
        "dataset-version.json", sha, Json::object(), prepared_cache);
  };
  for (const auto &job : store.LoadModelTrainingJobs()) {
    if ((!node.empty() && job.node_name != node) ||
        (!include_caches && job.method == "ctc_cache") || job.hidden ||
        job.runner_profile == "naim-executor" ||
        (job.status != "completed" && job.status != "stopped"))
      continue;
    try {
      const auto report = Report(store, job);
      if (report.empty())
        continue;
      const auto config = Json::parse(job.training_config_json);
      if (job.method == "dataset_prepare" &&
          report.value("inspection", Json::object()).value("valid", false))
        dataset(job.node_name, report.value("dataset_path", job.output_root),
                report.value("dataset_artifact", Json::object()),
                job.output_name,
                !report.value("dataset_sources", Json::array()).empty(),
                report.value("artifact_type", std::string{}) == "text_dataset");
      if (config.contains("dataset_root") &&
          config.contains("dataset_artifact"))
        dataset(job.node_name, config.at("dataset_root"),
                config.at("dataset_artifact"),
                config.at("dataset_artifact").value("version", job.output_name),
                !config.value("dataset_sources", Json::array()).empty(), false,
                true);
      for (const auto &source : config.value("dataset_sources", Json::array()))
        if (source.contains("dataset_root") &&
            source.contains("dataset_artifact"))
          dataset(job.node_name, source.at("dataset_root"),
                  source.at("dataset_artifact"),
                  source.value("name", job.output_name), false, false, true);
      if (job.method == "ctc_cache" && report.value("complete", false)) {
        Json constraints = Json::object();
        // These fields define the native cache. Assignment progress fields do
        // not belong to its on-disk manifest.
        for (const auto *key :
             {"encoder_sha256", "audio_feature_layer", "base_config_sha256",
              "world_size", "feature_sources", "training_manifest_sha256",
              "validation_manifest_sha256", "vocabulary_sha256",
              "runtime_image", "recordings", "expected_recordings", "complete",
              "cached_audio_hours", "training_audio_hours", "files"})
          if (report.contains(key))
            constraints[key] = report.at(key);
        if (constraints.contains("files") && !constraints.at("files").empty() &&
            constraints.contains("encoder_sha256") &&
            constraints.contains("vocabulary_sha256"))
          add(job.node_name, job.output_root, job.output_name, "cache",
              "gemma-audio-features-v1", "feature-cache.json", "", constraints);
      }
    } catch (const std::exception &) {
      // An incomplete historical result is not a selectable source.
    }
  }
  auto output = Json::array();
  for (const auto &[_, source] : sources)
    output.push_back(source);
  return output;
}

Json TrainingStorageReuseHints(ControllerStore &store,
                               const std::string &db_path,
                               const std::string &node) {
  static std::mutex mutex;
  static std::map<std::string,
                  std::pair<std::chrono::steady_clock::time_point, Json>>
      cache;
  std::lock_guard lock(mutex);
  const auto now = std::chrono::steady_clock::now();
  std::erase_if(cache,
                [&](const auto &item) { return item.second.first <= now; });
  auto &entry = cache[db_path + "\n" + node];
  if (entry.first <= now) {
    entry.second = Json::array();
    for (const auto &source :
         TrainingNativeArtifactSources(store, node, false)) {
      if (source.at("node_name") != node || entry.second.size() >= 512)
        continue;
      const auto &constraints = source.at("manifest_constraints");
      const auto sha = source.value("manifest_sha256", std::string{});
      if (sha.size() != 64 && constraints.empty())
        continue;
      Json hint{{"source_path", source.at("source_path")},
                {"marker", source.at("marker")},
                {"manifest_sha256", sha}};
      if (!constraints.empty()) {
        hint["constraint_sha256"] = naim::ComputeSha256Hex(constraints.dump());
        hint["constraint_keys"] = Json::array();
        for (const auto &[key, value] : constraints.items()) {
          (void)value;
          hint["constraint_keys"].push_back(key);
        }
      }
      entry.second.push_back(std::move(hint));
    }
    entry.first = now + std::chrono::minutes(5);
  }
  return entry.second;
}

Json ResolveTrainingNativeArtifactSource(ControllerStore &store,
                                         const std::string &id,
                                         const std::string &node) {
  for (const auto &source : TrainingNativeArtifactSources(store))
    if (source.at("id") == id) {
      if (source.at("node_name") != node)
        throw std::invalid_argument(
            "Select the node that already holds this native source copy.");
      return source;
    }
  throw std::invalid_argument(
      "Select a checked native source from completed work.");
}
} // namespace naim::controller
