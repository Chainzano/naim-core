#pragma once

#include <memory>
#include <string>

namespace naim::worker {

class WorkerPlaneGateway final {
 public:
  WorkerPlaneGateway(int listen_port, int upstream_port, std::string alias,
                     bool self_test = false);
  ~WorkerPlaneGateway();

  WorkerPlaneGateway(const WorkerPlaneGateway&) = delete;
  WorkerPlaneGateway& operator=(const WorkerPlaneGateway&) = delete;

  void Start();
  void Stop() noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace naim::worker
