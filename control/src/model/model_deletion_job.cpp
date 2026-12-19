#include "naim/control/model/model_deletion_job.h"

#include <algorithm>
#include <iterator>
#include <set>

#include "naim/control/model/model_library_job_kind.h"

namespace naim::controller {

std::string ModelDeletionJob::ItemPath(const Record& job) {
  return job.target_paths.empty() ? std::string{} : job.target_paths.front();
}

bool ModelDeletionJob::IsActive(const Record& job) {
  return ModelLibraryJobKind::IsDeletion(job) &&
         (job.status == "queued" || job.status == "running");
}

std::vector<std::string> ModelDeletionJob::PathsOf(const Record& job) {
  auto paths = job.target_paths;
  paths.insert(paths.end(), job.retained_output_paths.begin(), job.retained_output_paths.end());
  if (!job.staging_directory.empty()) {
    paths.push_back(job.staging_directory);
  }
  // A quantization reads a path. A download can read a file address.
  constexpr std::string_view kFile = "file://";
  for (const auto& source : job.source_urls) {
    if (source.starts_with("/")) {
      paths.push_back(source);
    } else if (source.starts_with(kFile)) {
      paths.push_back(source.substr(kFile.size()));
    }
  }
  return paths;
}

void ModelDeletionJob::Complete(Record& job, const std::string& now) {
  job.status = "completed";
  job.phase = "completed";
  job.error_message.clear();
  job.retained_output_paths.clear();
  job.bytes_done = job.bytes_total.value_or(0);
  job.updated_at = now;
}

void ModelDeletionJob::Fail(Record& job, const std::string& reason,
                            const std::vector<std::string>& remaining, const std::string& now) {
  job.status = "failed";
  job.phase = "failed";
  job.error_message = reason;
  job.retained_output_paths = remaining;
  job.updated_at = now;
}

std::vector<std::string> ModelDeletionJob::DeletedFiles(const Record& job) {
  std::vector<std::string> deleted;
  if (job.status != "completed" && job.status != "failed") {
    return deleted;
  }
  const std::set<std::string> remaining(job.retained_output_paths.begin(),
                                        job.retained_output_paths.end());
  std::ranges::copy_if(job.source_urls, std::back_inserter(deleted),
                       [&](const std::string& file) { return !remaining.contains(file); });
  return deleted;
}

void ModelDeletionJob::Describe(const Record& job, nlohmann::json& payload) {
  payload["path"] = ItemPath(job);
  payload["deleted_paths"] = DeletedFiles(job);
  payload["remaining_paths"] = job.retained_output_paths;
  payload["source_urls"] = nlohmann::json::array();
  payload["retained_output_paths"] = nlohmann::json::array();
}

}  // namespace naim::controller
