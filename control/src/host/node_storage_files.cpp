#include "naim/control/host/node_storage_files.h"

#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/model/model_library_job_kind.h"

namespace naim::controller {

using nlohmann::json;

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
