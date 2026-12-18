#include "naim/host/app/hostd_training_artifact_publication.h"
#include "naim/host/app/hostd_training_file_cache.h"
#include "naim/host/state_apply/hostd_training_paths.h"
#include "naim/security/crypto_utils.h"

#include <algorithm>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>

namespace naim::hostd {
namespace {
using Json = nlohmann::json;
void Digest(const Json &value) {
  if (!value.is_string())
    throw std::runtime_error("The publication needs a file checksum.");
  const auto text = value.get<std::string>();
  if (text.size() != 64 || !std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      }))
    throw std::runtime_error(
        "The publication needs a lowercase SHA-256 checksum.");
}
std::filesystem::path Relative(const std::string &text) {
  const std::filesystem::path path(text);
  if (text.empty() || path.is_absolute() ||
      path.lexically_normal().generic_string() != text ||
      text.find('\\') != std::string::npos ||
      text.find('\0') != std::string::npos ||
      std::any_of(path.begin(), path.end(),
                  [](const auto &part) { return part == "." || part == ".."; }))
    throw std::runtime_error("The publication contains an invalid file name.");
  return path;
}
bool Within(const std::filesystem::path &path,
            const std::filesystem::path &root) {
  const auto relative = path.lexically_relative(root);
  return !relative.empty() && relative != "." && !relative.is_absolute() &&
         std::none_of(relative.begin(), relative.end(),
                      [](const auto &part) { return part == ".."; });
}
} // namespace

void PublishTrainingFileLocally(
    const Json &job, const std::filesystem::path &source,
    const std::string &relative, const std::string &sha, std::uintmax_t size,
    const std::function<void(std::uintmax_t)> &progress) {
  Digest(sha);
  const auto &context = job.at("_training_path_context");
  const TrainingPaths paths(context);
  const auto output = std::filesystem::weakly_canonical(
      job.at("output_root").get<std::string>());
  paths.ValidateOutput(output);
  paths.ValidateMount(source);
  if (!Within(std::filesystem::weakly_canonical(source), output) ||
      std::filesystem::is_symlink(source) ||
      !std::filesystem::is_regular_file(source))
    throw std::runtime_error(
        "Publish only checked files from this assignment.");
  const auto target =
      std::filesystem::path(context.at("storage_root").get<std::string>()) /
      Relative(relative);
  paths.ValidateOutput(target);
  std::filesystem::create_directories(target.parent_path());
  paths.ValidateOutput(target);
  if (!std::filesystem::exists(target)) {
    std::error_code error;
    std::filesystem::create_hard_link(source, target, error);
    if (error && error != std::errc::file_exists)
      throw std::runtime_error("Canonical storage could not link this file: " +
                               error.message());
  }
  if (std::filesystem::is_symlink(target) ||
      !std::filesystem::is_regular_file(target) ||
      std::filesystem::file_size(target) != size ||
      naim::ComputeFileSha256Hex(target.string(), progress) != sha)
    throw std::runtime_error(
        "The canonical file differs from its checked bytes.");
}

void PublishTrainingArtifactFiles(const Json &job, const std::string &target,
                                  Json &report,
                                  const TrainingFilePublisher &publish,
                                  const TrainingStorageVerifier &verify,
                                  const TrainingBatchPublisher &batch) {
  const TrainingPaths paths(job.at("_training_path_context"));
  const auto output = std::filesystem::weakly_canonical(
      job.at("output_root").get<std::string>());
  paths.ValidateOutput(output);
  report["storage_publication"] = {
      {"type", "files-v2"}, {"status", "publishing"}, {"node_name", target}};
  std::vector<Json *> artifacts;
  auto &outputs = report.at("outputs");
  if (!outputs.is_object())
    throw std::runtime_error(
        "The executor returned invalid publication outputs.");
  for (auto &item : outputs)
    if (item.contains("path"))
      artifacts.push_back(&item);
  if (report.contains("materialized_replicas")) {
    auto &replicas = report.at("materialized_replicas");
    if (!replicas.is_array() || replicas.size() > 4096)
      throw std::runtime_error(
          "The executor returned invalid dependency copies.");
    for (auto &item : replicas)
      artifacts.push_back(&item);
  }
  std::set<std::pair<std::string, std::string>> published;
  std::vector<TrainingStorageFile> pending;
  std::vector<naim::storage::BatchFile> batch_files;
  const auto send = [&](const std::filesystem::path &source,
                        const std::string &relative, const std::string &sha,
                        std::uintmax_t size) {
    if (published.insert({relative, sha}).second) {
      if (verify)
        pending.push_back({relative, sha, size});
      else if (batch)
        batch_files.push_back({source, relative, sha, size});
      else
        publish(source, relative, sha, size);
    }
  };
  for (auto *descriptor : artifacts) {
    auto &item = *descriptor;
    if (!item.at("artifact_contract_version").is_number_integer() ||
        item.at("artifact_contract_version") != 2)
      throw std::runtime_error(
          "Update this executor image to publish artifact contract v2.");
    Digest(item.at("sha256"));
    Digest(item.at("manifest_sha256"));
    const auto source =
        std::filesystem::weakly_canonical(item.at("path").get<std::string>());
    const auto manifest = std::filesystem::weakly_canonical(
        item.at("manifest_path").get<std::string>());
    if (!Within(source, output) || !Within(manifest, output) ||
        !std::filesystem::is_regular_file(manifest))
      throw std::runtime_error(
          "Publish only measured files inside this assignment directory.");
    if (std::filesystem::file_size(manifest) > 512ULL * 1024 * 1024)
      throw std::runtime_error(
          "The artifact manifest is too large. Use a sharded dataset.");
    std::ifstream input(manifest, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
    if (!input || naim::ComputeSha256Hex(bytes) !=
                      item.at("manifest_sha256").get<std::string>())
      throw std::runtime_error(
          "The checked artifact manifest changed before publication.");
    const auto document = Json::parse(bytes);
    for (const auto *key : {"artifact_contract_version", "kind", "format",
                            "sha256", "dependencies"})
      if (document.at(key) != item.at(key))
        throw std::runtime_error("The artifact descriptor differs from its "
                                 "checked publication manifest.");
    const auto &files = document.at("files");
    if (!files.is_array() || files.empty() || files.size() > 1000000)
      throw std::runtime_error(
          "The artifact needs a bounded nonempty file manifest.");
    const auto prefix = "training/artifacts/v2/" +
                        item.at("sha256").get<std::string>() + "/payload";
    const bool single_file = std::filesystem::is_regular_file(source);
    std::set<std::string> names;
    std::uintmax_t total = 0;
    struct File {
      std::filesystem::path path;
      std::string relative, sha;
      std::uintmax_t size;
    };
    std::vector<File> measured;
    for (const auto &entry : files) {
      const auto relative = Relative(entry.at("path"));
      Digest(entry.at("sha256"));
      if (!entry.at("size_bytes").is_number_integer() ||
          entry.at("size_bytes") < 0 ||
          entry.at("size_bytes") > std::numeric_limits<std::int64_t>::max() ||
          !names.insert(relative.generic_string()).second)
        throw std::runtime_error("The artifact file size or name is invalid.");
      const auto size = entry.at("size_bytes").get<std::uintmax_t>();
      const auto file = single_file ? source : source / relative;
      const auto real = std::filesystem::weakly_canonical(file);
      if ((single_file &&
           (files.size() != 1 || relative != source.filename())) ||
          (!single_file && !Within(real, source)) ||
          std::filesystem::is_symlink(file) ||
          !std::filesystem::is_regular_file(real) ||
          std::filesystem::file_size(real) != size ||
          size > std::numeric_limits<std::uintmax_t>::max() - total)
        throw std::runtime_error(
            "An artifact file changed or left its measured directory.");
      total += size;
      measured.push_back({real, prefix + "/" + relative.generic_string(),
                          entry.at("sha256"), size});
    }
    if (item.at("file_count") != files.size() || item.at("size_bytes") != total)
      throw std::runtime_error(
          "The artifact totals differ from its checked file manifest.");
    for (const auto &file : measured)
      send(file.path, file.relative, file.sha, file.size);
    const auto manifest_relative =
        "training/artifacts/manifests/" +
        item.at("manifest_sha256").get<std::string>() + ".json";
    send(manifest, manifest_relative, item.at("manifest_sha256"), bytes.size());
    if (verify && !pending.empty()) {
      verify(pending);
      pending.clear();
    }
    item["storage_publication"] = {
        {"type", "files-v2"},
        {"status", "verified"},
        {"node_name", target},
        {"payload_kind", single_file ? "file" : "directory"},
        {"payload_relative_path",
         single_file ? prefix + "/" + source.filename().generic_string()
                     : prefix},
        {"manifest_relative_path", manifest_relative},
        {"manifest_sha256", item.at("manifest_sha256")},
        {"size_bytes", total},
        {"file_count", files.size()}};
  }
  if (batch && !batch_files.empty())
    batch(batch_files);
  report["storage_publication"] = {
      {"type", "files-v2"}, {"status", "verified"}, {"node_name", target}};
}

void MaterializeTrainingArtifactFiles(
    Json &job, const std::string &node, const TrainingFileAcquirer &acquire,
    const TrainingBatchAcquirer &batch,
    const std::function<bool()> &may_continue,
    const std::function<void(std::uintmax_t, std::uintmax_t)> &on_wait) {
  auto &config = job.at("training_config");
  const auto references = config.value("executor_files", Json::array());
  if (!references.is_array() || references.size() > 4096)
    throw std::runtime_error("The executor has too many input file versions.");
  if (references.empty())
    return;
  const TrainingPaths paths(job.at("_training_path_context"));
  const auto output = std::filesystem::weakly_canonical(
      job.at("output_root").get<std::string>());
  paths.ValidateOutput(output);
  std::map<std::string, Json> prepared;
  for (const auto &reference : references) {
    Digest(reference.at("sha256"));
    Digest(reference.at("manifest_sha256"));
    const auto id = reference.at("sha256").get<std::string>();
    if (prepared.contains(id))
      throw std::runtime_error("An input file version was scheduled twice.");
    const auto target =
        std::filesystem::path(reference.at("target_root").get<std::string>());
    if (!target.is_absolute() ||
        !Within(std::filesystem::weakly_canonical(target), output))
      throw std::runtime_error(
          "Prepare input files inside their assignment directory.");
    paths.ValidateOutput(target);
    std::filesystem::create_directories(target);
    const auto manifest = target / "checked-manifest.json";
    paths.ValidateOutput(manifest);
    const auto source_node =
        reference.at("storage_node_name").get<std::string>();
    acquire(source_node,
            reference.at("manifest_source_path").get<std::string>(), manifest,
            reference.at("manifest_sha256"));
    if (!std::filesystem::is_regular_file(manifest) ||
        std::filesystem::is_symlink(manifest) ||
        std::filesystem::file_size(manifest) > 512ULL * 1024 * 1024)
      throw std::runtime_error(
          "The input file manifest is missing or too large.");
    std::ifstream input(manifest, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
    if (!input || naim::ComputeSha256Hex(bytes) !=
                      reference.at("manifest_sha256").get<std::string>())
      throw std::runtime_error("The input file manifest checksum changed.");
    const auto document = Json::parse(bytes);
    const auto &files = document.at("files");
    if (document.at("artifact_contract_version") != 2 ||
        document.at("sha256") != id || !files.is_array() || files.empty() ||
        files.size() > 1000000)
      throw std::runtime_error(
          "The checked input file manifest has invalid content.");
    const auto kind = reference.at("payload_kind").get<std::string>();
    if (kind != "file" && kind != "directory")
      throw std::runtime_error(
          "The input payload must be a file or a directory.");
    const std::filesystem::path source(
        reference.at("payload_source_path").get<std::string>());
    if (!source.is_absolute() || source.lexically_normal() != source ||
        source == "/")
      throw std::runtime_error("The canonical payload source is invalid.");
    const auto payload = target / "payload";
    std::set<std::string> names;
    std::vector<naim::storage::BatchFile> batch_files;
    for (const auto &file : files) {
      const auto relative = Relative(file.at("path"));
      Digest(file.at("sha256"));
      if (!names.insert(relative.generic_string()).second ||
          !file.at("size_bytes").is_number_integer() ||
          file.at("size_bytes") < 0 ||
          file.at("size_bytes") > std::numeric_limits<std::int64_t>::max() ||
          (kind == "file" &&
           (files.size() != 1 || relative != source.filename())))
        throw std::runtime_error(
            "The input manifest has an invalid file name or size.");
      const auto destination = payload / relative;
      paths.ValidateOutput(destination);
      if (!Within(std::filesystem::weakly_canonical(destination), output))
        throw std::runtime_error(
            "An input file left its assignment directory.");
      std::filesystem::create_directories(destination.parent_path());
      if (file.at("size_bytes") == 0) {
        if (file.at("sha256") != naim::ComputeSha256Hex(""))
          throw std::runtime_error(
              "An empty input file has an invalid checksum.");
        if (!std::filesystem::exists(destination)) {
          std::ofstream empty(destination);
        }
      } else {
        batch_files.push_back(
            {destination,
             (kind == "file" ? source : source / relative).string(),
             file.at("sha256"), file.at("size_bytes")});
        continue;
      }
      if (std::filesystem::is_symlink(destination) ||
          !std::filesystem::is_regular_file(destination) ||
          std::filesystem::file_size(destination) !=
              file.at("size_bytes").get<std::uintmax_t>())
        throw std::runtime_error(
            "An acquired input file has an invalid size or type.");
    }
    if (!batch_files.empty()) {
      AcquireTrainingCachedFiles(job, source_node, batch_files, acquire, batch,
                                 may_continue, on_wait);
      for (const auto &file : batch_files)
        if (std::filesystem::is_symlink(file.source) ||
            !std::filesystem::is_regular_file(file.source) ||
            std::filesystem::file_size(file.source) != file.size_bytes)
          throw std::runtime_error(
              "An acquired input batch has an invalid file size or type.");
    }
    // A compact verified-version index lets admission count an already cached
    // input once. Telemetry validates that every member is still present.
    const auto versions = std::filesystem::path(job.at("_training_path_context")
                                                    .at("storage_root")
                                                    .get<std::string>()) /
                          "training/cache/versions";
    paths.ValidateOutput(versions);
    std::filesystem::create_directories(versions);
    const auto index = versions / (id + ".json");
    paths.ValidateOutput(index);
    {
      std::ofstream saved(index.string() + "." +
                          naim::ComputeSha256Hex(output.string()) + ".tmp");
      saved << Json{{"sha256", id}, {"files", files}}.dump();
      saved.close();
      if (!saved)
        throw std::runtime_error("Cannot record the checked cache version.");
      std::filesystem::rename(index.string() + "." +
                                  naim::ComputeSha256Hex(output.string()) +
                                  ".tmp",
                              index);
    }
    prepared.emplace(
        id,
        Json{
            {"path",
             (kind == "file" ? payload / source.filename() : payload).string()},
            {"path_kind", kind},
            {"node_name", node},
            {"manifest_path", manifest.string()},
            {"manifest_sha256", reference.at("manifest_sha256")},
            {"manifest_relative_path",
             manifest.lexically_relative(output).generic_string()}});
  }
  std::size_t visits = 0;
  std::function<void(Json &, int)> rewrite = [&](Json &item, int depth) {
    if (item.is_array()) {
      if (depth >= 32 || ++visits > 4096 || item.size() > 256)
        throw std::runtime_error("The input artifact list is too large.");
      for (auto &child : item)
        rewrite(child, depth + 1);
      return;
    }
    if (!item.is_object() || !item.contains("path"))
      return;
    if (depth >= 32 || ++visits > 4096)
      throw std::runtime_error(
          "The input artifact dependency tree is too large.");
    if (item.value("transfer", Json::object()).value("type", std::string{}) ==
        "files-v2") {
      const auto &selected = prepared.at(item.at("sha256").get<std::string>());
      item.update(selected);
      item.erase("transfer");
    }
    for (auto &child : item["dependency_bindings"])
      rewrite(child, depth + 1);
  };
  for (auto &item : config.at("executor_inputs"))
    rewrite(item, 0);
}
void PrepareNativeTrainingArtifactView(
    Json &job, const std::function<bool()> &may_continue) {
  auto &config = job.at("training_config");
  if (!config.contains("native_source"))
    return;
  const auto selected = config.at("native_source");
  const TrainingPaths paths(job.at("_training_path_context"));
  const auto output = std::filesystem::weakly_canonical(
      job.at("output_root").get<std::string>());
  paths.ValidateOutput(output);
  const auto source_path =
      std::filesystem::path(selected.at("source_path").get<std::string>());
  auto source = std::filesystem::weakly_canonical(source_path);
  paths.ValidateMount(source);
  const auto marker_relative = Relative(selected.at("marker"));
  // The native dataset materializer records its cache root and writes the
  // checked payload in its declared prepared/ child directory.
  if (selected.value("prepared_cache", false) &&
      !std::filesystem::is_regular_file(source / marker_relative)) {
    source = std::filesystem::weakly_canonical(source / "prepared");
    paths.ValidateMount(source);
  }
  if (!source_path.is_absolute() || std::filesystem::is_symlink(source_path) ||
      !std::filesystem::is_directory(source) || Within(source, output) ||
      Within(output, source))
    throw std::runtime_error(
        "Select an existing native source outside this assignment.");
  const auto marker = source / marker_relative;
  if (std::filesystem::is_symlink(marker) ||
      !std::filesystem::is_regular_file(marker) ||
      std::filesystem::file_size(marker) > 512ULL * 1024 * 1024)
    throw std::runtime_error(
        "The native source manifest is missing or too large.");
  std::ifstream input(marker, std::ios::binary);
  const std::string bytes((std::istreambuf_iterator<char>(input)), {});
  if (!input)
    throw std::runtime_error("The native source manifest could not be read.");
  const auto sha = naim::ComputeSha256Hex(bytes);
  const auto document = Json::parse(bytes);
  const auto expected_sha = selected.value("manifest_sha256", std::string{});
  if (!expected_sha.empty()) {
    Digest(expected_sha);
    if (sha != expected_sha)
      throw std::runtime_error("The selected native source manifest changed.");
  } else {
    const auto constraints = selected.at("manifest_constraints");
    if (!constraints.is_object() || !constraints.contains("files") ||
        !constraints.value("complete", false))
      throw std::runtime_error(
          "The native cache has no completed source receipt.");
    for (auto item = constraints.begin(); item != constraints.end(); ++item)
      if (!document.contains(item.key()) ||
          document.at(item.key()) != item.value())
        throw std::runtime_error(
            "The native cache differs from its completed source receipt.");
  }
  if (selected.at("kind") == "dataset" &&
      document.at("format") != selected.at("format"))
    throw std::runtime_error(
        "The native dataset format differs from the selected source.");
  const auto &files = document.at("files");
  if (!files.is_array() || files.empty() || files.size() > 1000000)
    throw std::runtime_error(
        "The native source needs a bounded file manifest.");
  const auto target = output / "native-source";
  paths.ValidateOutput(target);
  std::filesystem::create_directories(target);
  const auto link = [&](const std::filesystem::path &origin,
                        const std::filesystem::path &relative) {
    if (!may_continue())
      throw std::runtime_error("Native source preparation was stopped.");
    const auto actual = std::filesystem::weakly_canonical(origin);
    const auto destination = target / relative;
    paths.ValidateMount(actual);
    paths.ValidateOutput(destination);
    if (!Within(actual, source) || std::filesystem::is_symlink(origin) ||
        !std::filesystem::is_regular_file(actual) ||
        !Within(std::filesystem::weakly_canonical(destination), target))
      throw std::runtime_error(
          "A native source file left its checked directory.");
    std::filesystem::create_directories(destination.parent_path());
    if (!std::filesystem::exists(destination)) {
      std::error_code error;
      std::filesystem::create_hard_link(actual, destination, error);
      if (error)
        throw std::runtime_error(
            "Native adoption requires a hard link; no payload copy was made: " +
            error.message());
    }
    if (std::filesystem::is_symlink(destination) ||
        !std::filesystem::equivalent(actual, destination))
      throw std::runtime_error("The native view contains a different file.");
  };
  std::set<std::string> names;
  for (const auto &file : files) {
    const auto relative = Relative(file.at("path"));
    Digest(file.at("sha256"));
    if (!names.insert(relative.generic_string()).second ||
        relative == marker_relative)
      throw std::runtime_error(
          "The native source has duplicate or recursive manifest entries.");
    link(source / relative, relative);
  }
  link(marker, marker_relative);
  config["native_source"] = {
      {"id", selected.at("id")},         {"kind", selected.at("kind")},
      {"format", selected.at("format")}, {"marker", selected.at("marker")},
      {"path", target.string()},         {"manifest_sha256", sha}};
}
} // namespace naim::hostd
