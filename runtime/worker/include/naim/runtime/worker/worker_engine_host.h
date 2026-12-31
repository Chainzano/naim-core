#pragma once

#include <optional>
#include <string>

#include "naim/runtime/worker/worker_config.h"
#include "naim/runtime/worker/worker_model_resolver.h"
#include "naim/runtime/worker/worker_signal_service.h"
#include "naim/runtime/worker/worker_status_service.h"

namespace naim::worker {

class WorkerEngineHost final {
 public:
  explicit WorkerEngineHost(WorkerConfig config);
  ~WorkerEngineHost();

  WorkerEngineHost(const WorkerEngineHost&) = delete;
  WorkerEngineHost& operator=(const WorkerEngineHost&) = delete;

  int Run();

 private:
  // The worker holds a GPU slot of a replica. The infer container of the
  // replica runs the model engine on that GPU.
  int RunIdleWorker();
  int RunLocalWorker();

  WorkerConfig config_;
  WorkerSignalService signal_service_;
  WorkerModelResolver model_resolver_;
  WorkerStatusService status_service_;
  std::string started_at_;
  std::optional<std::string> loaded_model_path_;
};

}  // namespace naim::worker
