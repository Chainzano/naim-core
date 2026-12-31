#pragma once

#include <sqlite3.h>

#include <memory>
#include <string>
#include <string_view>

#include "naim/runtime/worker/worker_config.h"

namespace naim::worker {

class WorkerJobPlane final {
 public:
  explicit WorkerJobPlane(const WorkerConfig& config);
  ~WorkerJobPlane();

  WorkerJobPlane(const WorkerJobPlane&) = delete;
  WorkerJobPlane& operator=(const WorkerJobPlane&) = delete;

  void MarkRunning();
  void StopAndDelete();

 private:
  void Record(std::string_view event);

  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_{nullptr,
                                                         &sqlite3_close};
  std::string name_;
  int journal_fd_ = -1;
};

}  // namespace naim::worker
