#include "naim/control/host/node_storage_files.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/model/model_library_job_kind.h"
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

void TrainingInputs(const json& config, const std::string& source, ReadRoots& roots) {
  const auto archive = [&](const json& item) {
    if (item.value("storage_node_name", "") == source)
      roots.files.push_back(item.at("archive_path").get<std::string>());
  };
  for (const auto& item : config.value("executor_archives", json::array())) archive(item);
  for (const auto* key : {"model_artifact", "dataset_artifact"})
    if (config.contains(key)) archive(config.at(key));
  for (const auto& item : config.value("dataset_sources", json::array()))
    if (!item.value("cache_root", "").empty()) archive(item.at("dataset_artifact"));
  for (const auto& item : config.value("executor_files", json::array())) {
    if (item.value("storage_node_name", "") != source) continue;
    roots.files.push_back(item.at("manifest_source_path").get<std::string>());
    const auto kind = item.at("payload_kind").get<std::string>();
    const auto path = item.at("payload_source_path").get<std::string>();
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
  const auto digest = [](const std::string& value) {
    return value.size() == 64 && std::all_of(value.begin(), value.end(),
        [](unsigned char ch) { return std::isxdigit(ch); });
  };
  const auto base = std::filesystem::path(storage) / "training/artifacts";
  for (const auto* group : {"outputs", "materialized_replicas"}) {
    if (!report.contains(group)) continue;
    for (const auto& item : report.at(group)) {
      if (!item.contains("path")) continue;
      const auto sha = item.at("sha256").get<std::string>();
      const auto manifest = item.at("manifest_sha256").get<std::string>();
      if (!digest(sha) || !digest(manifest)) continue;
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
                                        const std::vector<std::string>& paths) const {
  if (assignment_id <= 0 || paths.empty() || paths.size() > 256) return {};
  const auto assignment = store_.LoadActiveTransferAssignment(requester, assignment_id);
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
    } else if (assignment->assignment_type == "model-training-run") {
      const auto& config = data.at("training_config");
      if (!config.value("controller_workflow_inputs", false)) return {};
      TrainingInputs(config, source, roots);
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
