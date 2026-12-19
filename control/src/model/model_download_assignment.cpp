#include "naim/control/model/model_download_assignment.h"

#include <cstdint>

#include "naim/control/host/host_assignment_job.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/model/model_library_service.h"

namespace naim::controller {

using nlohmann::json;

ModelDownloadAssignment::ModelDownloadAssignment(naim::ControllerStore& store) : store_(store) {}

bool ModelDownloadAssignment::MayContinue(const naim::HostAssignment& assignment) const {
  const auto job = store_.LoadModelLibraryDownloadJob(HostAssignmentJob::Id(assignment));
  return job.has_value() && !ModelLibraryService::IsStopRequested(*job);
}

void ModelDownloadAssignment::RecordProgress(const naim::HostAssignment& assignment,
                                             const json& progress) const {
  Update(assignment, [&](Job& job) {
    if (!ModelLibraryService::IsStopRequested(job)) {
      job.status = "running";
    }
    job.phase = progress.value("phase", std::string("running"));
    job.current_item = progress.value("detail", std::string{});
    if (progress.contains("bytes_done") && progress["bytes_done"].is_number_integer()) {
      job.bytes_done = progress["bytes_done"].get<std::int64_t>();
    }
    if (progress.contains("bytes_total") && progress["bytes_total"].is_number_integer()) {
      job.bytes_total = progress["bytes_total"].get<std::int64_t>();
    }
  });
}

void ModelDownloadAssignment::Complete(const naim::HostAssignment& assignment) const {
  Update(assignment, [](Job& job) {
    job.status = "completed";
    job.phase = "completed";
    job.current_item.clear();
    job.error_message.clear();
    if (job.bytes_total.has_value()) {
      job.bytes_done = *job.bytes_total;
    }
  });
}

void ModelDownloadAssignment::Fail(const naim::HostAssignment& assignment,
                                   const std::string& message) const {
  Update(assignment, [&](Job& job) {
    const bool stopped = ModelLibraryService::IsStopRequested(job);
    job.status = stopped ? "stopped" : "failed";
    job.phase = job.status;
    job.error_message = stopped ? std::string{} : message;
  });
}

void ModelDownloadAssignment::Update(const naim::HostAssignment& assignment,
                                     const std::function<void(Job&)>& change) const {
  const auto job_id = HostAssignmentJob::Id(assignment);
  if (job_id.empty()) {
    return;
  }
  auto job = store_.LoadModelLibraryDownloadJob(job_id);
  if (!job.has_value()) {
    return;
  }
  change(*job);
  job->updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  store_.UpsertModelLibraryDownloadJob(*job);
}

}  // namespace naim::controller
