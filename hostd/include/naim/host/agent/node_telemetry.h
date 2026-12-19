#pragma once

#include <chrono>
#include <cstdint>
#include <stop_token>
#include <string>

#include "naim/host/backend/hostd_backend_factory.h"
#include "naim/host/config/node_config_loader.h"
#include "naim/state/models.h"

namespace naim::hostd {

// Sends the load of the node and the state of its planes to the controller.
class NodeTelemetry final {
 public:
  NodeTelemetry(const IHostdBackendFactory& backends, const NaimNodeConfig& node);

  // Works until the stop.
  void Run(std::stop_token stop);

 private:
  // More frequent while a plane starts or changes. Also writes the reason to
  // the frame.
  static std::chrono::milliseconds Interval(HostTelemetryFrame& frame);

  const IHostdBackendFactory& backends_;
  const NaimNodeConfig& node_;
  std::chrono::milliseconds interval_{2000};
  std::uint64_t publish_duration_ms_ = 0;
  std::uint64_t publish_errors_ = 0;
  std::string publish_error_;
};

}  // namespace naim::hostd
