#include "naim/control/host/node_storage_files.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <set>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/model/model_library_job_kind.h"
#include "naim/control/training/training_artifacts.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

namespace {

struct ReadRoots {
  std::vector<std::string> files;
  std::vector<std::string> directories;

  bool Covers(const std::string& path) const {
    if (std::find(files.begin(), files.end(), path) != files.end()) return true;
    return std::any_of(directories.begin(), directories.end(), [&](const auto& root) {
      return path == root || path.starts_with(root + "/");
    });
  }
};

bool IsDigest(const std::string& value) {
  return value.size() == 64 && std::all_of(value.begin(), value.end(),
      [](unsigned char ch) { return std::isxdigit(ch); });
}

bool MatchesArchive(const json& reference, const std::string& source,
                    const std::string& path, const json& digest) {
  return reference.value("storage_node_name", "") == source &&
         reference.value("archive_path", "") == path &&
         reference.value("archive_sha256", json()) == digest;
}

int ArchiveProducer(const std::filesystem::path& path) {
  const auto name = path.filename().string();
  std::string_view number(name);
  if (!number.ends_with(".tar")) return 0;
  number.remove_suffix(4);
  if (number.starts_with("assignment-"))
    number.remove_prefix(11);
  else if (number.starts_with("publication-"))
    number.remove_prefix(12);
  else
    return 0;
  int id = 0;
  const auto end = number.data() + number.size();
  const auto result = std::from_chars(number.data(), end, id);
  return result.ec == std::errc{} && result.ptr == end && id > 0 ? id : 0;
}

void VerifiedTrainingArchives(ControllerStore& store, const std::string& source,
                              const std::filesystem::path& storage,
                              const std::vector<json>& requested,
                              std::optional<TrainingArtifacts>& artifacts, ReadRoots& roots) {
  std::set<int> assignments;
  auto datasets = json::array();
  for (const auto& reference : requested) {
    const auto path = reference.value("archive_path", "");
    if (const int id = ArchiveProducer(path); id > 0)
      assignments.insert(id);
    else
      datasets.push_back(reference);
  }
  if (!datasets.empty()) {
    if (!artifacts) artifacts.emplace(store);
    const auto receipts = artifacts->DatasetReceiptAssignments(source, datasets);
    assignments.insert(receipts.begin(), receipts.end());
  }
  for (const int assignment_id : assignments) {
    const auto assignment = store.LoadHostAssignment(assignment_id);
    if (!assignment || assignment->status != HostAssignmentStatus::Applied ||
        assignment->assignment_type != "model-training-run")
      continue;
    try {
      const auto data = json::parse(assignment->desired_state_json);
      const auto id = data.at("job_id").get<std::string>();
      const auto progress = json::parse(assignment->progress_json);
      const auto& report = progress.at("report");
      if (assignment->plane_name != "training:" + id ||
          report.value("job_id", "") != id ||
          report.value("assignment_id", 0) != assignment->id)
        continue;

      const std::filesystem::path output(data.at("output_root").get<std::string>());
      const auto add = [&](const std::string& path, const json& digest) {
        if (digest.is_string() && IsDigest(digest.get_ref<const std::string&>()) &&
            std::any_of(requested.begin(), requested.end(), [&](const auto& reference) {
              return MatchesArchive(reference, source, path, digest);
            }))
          roots.files.push_back(path);
      };
      if (assignment->node_name == source && data.value("method", "") == "dataset_prepare" &&
          report.value("status", "") == "completed" &&
          report.value("inspection", json::object()).value("valid", false)) {
        const auto dataset = report.value("dataset_artifact", json::object());
        const auto path = dataset.value("archive_path", "");
        const auto digest = dataset.value("archive_sha256", json());
        if (MatchesArchive(dataset, source, path, digest) &&
            (path == (output / "package/dataset.tar").generic_string() ||
             path == (output / "speech.tar").generic_string()))
          add(path, digest);
      }

      const auto publication = report.value("storage_publication", json::object());
      if (publication.value("status", "") != "verified" ||
          publication.value("node_name", "") != source ||
          publication.value("type", "") == "files-v2")
        continue;
      const auto planned = data.at("training_config").at("storage_publication");
      if (planned.value("node_name", "") != source) continue;
      const auto suffix = std::to_string(assignment->id) + ".tar";
      const auto path = assignment->node_name == source
          ? output / ("publication-" + suffix)
          : storage / planned.at("relative_root").get<std::string>() / id /
                ("assignment-" + suffix);
      if (path == storage / publication.at("relative_path").get<std::string>())
        add(path.generic_string(), publication.value("archive_sha256", json()));
    } catch (const json::exception&) {
      // Ignore unrelated or incomplete worker receipts.
    }
  }
}

void TrainingInputs(ControllerStore& store, const json& config,
                    const std::string& source, const std::filesystem::path& storage,
                    bool workflow_inputs, ReadRoots& roots) {
  std::vector<json> archives;
  std::optional<TrainingArtifacts> artifacts;
  const auto archive = [&](const json& item) {
    if (item.value("storage_node_name", "") != source) return;
    const auto raw = item.at("archive_path").get<std::string>();
    const std::filesystem::path path(raw);
    if (!path.is_absolute() || raw.find('\0') != std::string::npos ||
        raw.find('\\') != std::string::npos ||
        std::any_of(path.begin(), path.end(), [](const auto& part) {
          return part == "." || part == "..";
        }))
      return;
    // A configured storage root can end with a slash. Match the same path
    // that the worker sends after normalizing the repeated separator.
    const auto normalized = path.lexically_normal();
    const auto relative = normalized.lexically_relative(storage);
    if (relative.empty() || relative == "." || relative.is_absolute() ||
        *relative.begin() == "..")
      return;
    if (workflow_inputs) {
      roots.files.push_back(normalized.generic_string());
    } else {
      archives.push_back(item);
      archives.back()["archive_path"] = normalized.generic_string();
    }
  };
  for (const auto& item : config.value("executor_archives", json::array())) archive(item);
  for (const auto* key : {"model_artifact", "dataset_artifact"})
    if (config.contains(key)) archive(config.at(key));
  for (const auto& item : config.value("dataset_sources", json::array()))
    if (!item.value("cache_root", "").empty()) archive(item.at("dataset_artifact"));
  if (!workflow_inputs) VerifiedTrainingArchives(store, source, storage, archives, artifacts, roots);

  for (const auto& item : config.value("executor_files", json::array())) {
    if (item.value("storage_node_name", "") != source) continue;
    const auto manifest = item.at("manifest_source_path").get<std::string>();
    const auto kind = item.at("payload_kind").get<std::string>();
    const auto path = item.at("payload_source_path").get<std::string>();
    if (!workflow_inputs) {
      // Match the exact manifest and payload of a ready, checked publication.
      const auto sha = item.at("sha256").get<std::string>();
      const auto manifest_sha = item.at("manifest_sha256").get<std::string>();
      if (!artifacts) artifacts.emplace(store);
      const auto replicas = artifacts->ReadyReplicas(sha);
      const bool verified = std::any_of(replicas.begin(), replicas.end(), [&](const json& replica) {
        const auto publication = replica.value("storage_publication", json::object());
        return publication.value("type", "") == "files-v2" &&
               publication.value("status", "") == "verified" &&
               publication.value("node_name", "") == source &&
               publication.value("manifest_sha256", "") == manifest_sha &&
               publication.value("payload_kind", "") == kind &&
               storage / publication.at("manifest_relative_path").get<std::string>() == manifest &&
               storage / publication.at("payload_relative_path").get<std::string>() == path;
      });
      if (!verified) continue;
    }
    roots.files.push_back(manifest);
    if (kind == "file") roots.files.push_back(path);
    if (kind == "directory") roots.directories.push_back(path);
  }
}

void ReleaseInputs(ControllerStore& store, const HostAssignment& assignment, const json& plan,
                   const std::string& source, const std::string& storage, ReadRoots& roots) {
  if (plan.at("storage_node_name").get<std::string>() != source) return;
  const auto original = store.LoadHostAssignment(plan.at("source_assignment_id").get<int>());
  if (!original || original->node_name != assignment.node_name ||
      original->assignment_type != "model-training-run") return;
  const auto progress = json::parse(original->progress_json);
  const auto& report = progress.at("report");
  if (report.at("job_id") != plan.at("job_id") ||
      plan.at("source_report_sha256").get<std::string>() != ComputeSha256Hex(report.dump())) return;
  const auto base = std::filesystem::path(storage) / "training/artifacts";
  for (const auto* group : {"outputs", "materialized_replicas"}) {
    if (!report.contains(group)) continue;
    for (const auto& item : report.at(group)) {
      if (!item.contains("path")) continue;
      const auto sha = item.at("sha256").get<std::string>();
      const auto manifest = item.at("manifest_sha256").get<std::string>();
      if (!IsDigest(sha) || !IsDigest(manifest)) continue;
      roots.files.push_back((base / "manifests" / (manifest + ".json")).generic_string());
      roots.directories.push_back((base / "v2" / sha / "payload").generic_string());
    }
  }
}

}  // namespace

int NodeStorageFiles::RequesterAssignment(const json& body) {
  const auto id = body.value("requester_assignment_id", json(nullptr));
  if (!id.is_number_integer() || id <= 0 || id > std::numeric_limits<int>::max()) return 0;
  return id.get<int>();
}

std::string NodeStorageFiles::ReadScope(const std::string& requester, int assignment_id,
                                        const std::string& source,
                                        const std::vector<std::string>& paths,
                                        int* cache_seconds) const {
  if (assignment_id <= 0 || paths.empty() || paths.size() > 256) return {};
  const auto assignment = store_.LoadActiveTransferAssignment(requester, assignment_id, cache_seconds);
  const auto host = store_.LoadRegisteredHost(source);
  if (!assignment || !host) return {};
  auto storage = NormalPath(StorageRoot(*host));
  if (storage.size() > 1 && storage.back() == '/') storage.pop_back();
  if (storage.empty() || storage == "/") return {};
  const auto data = json::parse(assignment->desired_state_json, nullptr, false);
  if (!data.is_object()) return {};
  ReadRoots roots;
  try {
    if (assignment->assignment_type == "apply-node-state") {
      const auto model = [&](const json& item, const char* field, bool select_source) {
        const auto node = item.value("source_node_name", "");
        const auto primary = item.value(field, "");
        if (primary.empty() || (!node.empty() && node != source)) return;
        auto list = item.value("source_paths", std::vector<std::string>{});
        if (list.empty()) list.push_back(primary);
        for (const auto& path : list) {
          auto root = NormalPath(path);
          if (root.size() > 1 && root.back() == '/') root.pop_back();
          if (root.empty() || root == storage || !CanSend(*host, root)) continue;
          if (node.empty() && (!select_source || FindModelSource("", root) != source)) continue;
          // A model can be a single file or a directory with manifest members.
          roots.directories.push_back(root);
        }
      };
      if (data.contains("bootstrap_model")) model(data.at("bootstrap_model"), "local_path", false);
      if (data.contains("instances")) {
        for (const auto& instance : data.at("instances")) {
          if (instance.value("node_name", "") != requester || !instance.contains("app_model_mounts"))
            continue;
          for (const auto& mount : instance.at("app_model_mounts")) model(mount, "source_path", true);
        }
      }
    } else if (assignment->assignment_type == "model-training-workspace-release") {
      ReleaseInputs(store_, *assignment, data.at("plan"), source, storage, roots);
    } else if (assignment->assignment_type == "model-training-run" ||
               assignment->assignment_type == "model-training-inspect") {
      const auto& config = data.at("training_config");
      const bool workflow_inputs = assignment->assignment_type == "model-training-run" &&
                                   data.value("controller_workflow_inputs", false);
      TrainingInputs(store_, config, source, storage, workflow_inputs, roots);
    }
  } catch (const json::exception&) {
    return {};
  }
  for (const auto& root : roots.directories) {
    if (root.empty() || root == storage || root == storage + "/" ||
        !CanSend(*host, root) || NormalPath(root) != root) return {};
  }
  for (const auto& path : paths) {
    if (path.find('\0') != std::string::npos || path.find('\\') != std::string::npos ||
        NormalPath(path) != path || path == storage || !CanSend(*host, path) || !roots.Covers(path))
      return {};
  }
  return "r" + std::to_string(assignment_id) + "-" +
         std::to_string(assignment->attempt_count) + "-";
}

NodeStorageFiles::NodeStorageFiles(naim::ControllerStore& store) : store_(store) {}

std::optional<std::string> NodeStorageFiles::FindModelSource(const std::string& node_name,
                                                             const std::string& path) const {
  if (!IsAbsoluteHostPath(path)) {
    return std::nullopt;
  }
  const auto normal_path = NormalPath(path);
  const auto sender = [&](const std::string& name) -> std::optional<std::string> {
    const auto host = store_.LoadRegisteredHost(name);
    return host.has_value() && CanSend(*host, normal_path)
               ? std::optional<std::string>(host->node_name)
               : std::nullopt;
  };
  if (!node_name.empty()) {
    return sender(node_name);
  }
  for (const auto& job : store_.LoadModelLibraryDownloadJobs("completed")) {
    if (job.node_name.empty() || !ModelLibraryJobKind::MakesFiles(job)) {
      continue;
    }
    std::vector<std::string> job_paths = job.retained_output_paths;
    job_paths.insert(job_paths.end(), job.target_paths.begin(), job.target_paths.end());
    for (const auto& job_path : job_paths) {
      if (NormalPath(job_path) != normal_path) {
        continue;
      }
      if (const auto found = sender(job.node_name)) {
        return found;
      }
    }
  }
  for (const auto& host : store_.LoadRegisteredHosts()) {
    if (CanSend(host, normal_path)) {
      return host.node_name;
    }
  }
  return std::nullopt;
}

bool NodeStorageFiles::CanSend(const naim::RegisteredHostRecord& host) {
  const auto session_age =
      host.session_expires_at.empty()
          ? std::nullopt
          : ControllerTimeSupport::TimestampAgeSeconds(host.session_expires_at);
  return host.registration_state == "registered" && host.session_state == "connected" &&
         session_age.has_value() && *session_age <= 0 &&
         (host.storage_role_enabled || host.derived_role == "storage" ||
          host.derived_role == "compute");
}

bool NodeStorageFiles::CanSend(const naim::RegisteredHostRecord& host, const std::string& path) {
  if (!CanSend(host) || !IsAbsoluteHostPath(path)) {
    return false;
  }
  const auto root = StorageRoot(host);
  return IsAbsoluteHostPath(root) && IsInside(path, root);
}

std::string NodeStorageFiles::StorageRoot(const naim::RegisteredHostRecord& host) {
  const auto capabilities = json::parse(host.capabilities_json, nullptr, false);
  return capabilities.is_object() && capabilities.contains("storage_root") &&
                 capabilities["storage_root"].is_string()
             ? capabilities["storage_root"].get<std::string>()
             : std::string{};
}

std::string NodeStorageFiles::NormalPath(const std::filesystem::path& path) {
  return path.lexically_normal().string();
}

bool NodeStorageFiles::IsAbsoluteHostPath(const std::string& path) {
  return !path.empty() && path.front() == '/' && path.rfind("/naim/", 0) != 0;
}

bool NodeStorageFiles::IsInside(const std::filesystem::path& path,
                                const std::filesystem::path& root) {
  const auto relative = path.lexically_normal().lexically_relative(root.lexically_normal());
  if (relative.empty()) {
    return true;
  }
  const auto text = relative.string();
  return text != ".." && text.rfind("../", 0) != 0 && text.rfind("..\\", 0) != 0;
}

}  // namespace naim::controller
