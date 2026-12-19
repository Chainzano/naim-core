#include "naim/host/agent/node_telemetry.h"

#include <algorithm>
#include <iostream>
#include <memory>

#include "naim/host/agent/stoppable_wait.h"
#include "naim/host/app/hostd_reporting_support.h"

namespace naim::hostd {
namespace {

using Clock = std::chrono::steady_clock;
constexpr int kFrameTtlMs = 10000;

std::uint64_t MillisecondsSince(const Clock::time_point start) {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
}

}  // namespace

NodeTelemetry::NodeTelemetry(const IHostdBackendFactory& backends, const NaimNodeConfig& node)
    : backends_(backends), node_(node) {}

void NodeTelemetry::Run(std::stop_token stop) {
  const HostdReportingSupport reports;
  std::unique_ptr<HostdBackend> backend;
  auto next_slow_part = Clock::now();
  do {
    const auto start = Clock::now();
    try {
      // The disks and the network change slowly, and their data costs more.
      const bool slow_part = start >= next_slow_part;
      if (slow_part) {
        next_slow_part = start + std::max<Clock::duration>(interval_ * 6, std::chrono::seconds(30));
      }
      auto frame =
          reports.BuildTelemetryFrame(node_.node_name, node_.storage_root, node_.state_root,
                                      static_cast<int>(interval_.count()), kFrameTtlMs, slow_part);
      frame.collector_duration_ms = MillisecondsSince(start);
      frame.publish_duration_ms = publish_duration_ms_;
      frame.publish_error_count = publish_errors_;
      frame.last_publish_error = publish_error_;
      interval_ = Interval(frame);
      const auto publish_start = Clock::now();
      if (!backend) {
        backend = backends_.CreateBackend(node_);
      }
      backend->UpsertHostTelemetry(frame);
      publish_duration_ms_ = MillisecondsSince(publish_start);
      publish_error_.clear();
    } catch (const std::exception& error) {
      ++publish_errors_;
      publish_error_ = error.what();
      std::cerr << "telemetry of the node failed: " << error.what() << "\n";
      backend.reset();
    }
    const auto rest =
        std::chrono::duration_cast<std::chrono::milliseconds>(start + interval_ - Clock::now());
    if (!StoppableWait::For(stop, std::max(rest, std::chrono::milliseconds(200)))) {
      return;
    }
  } while (true);
}

std::chrono::milliseconds NodeTelemetry::Interval(HostTelemetryFrame& frame) {
  std::chrono::milliseconds interval = std::chrono::seconds(3);
  frame.adaptive_reason = "plane-without-runtime";
  if (frame.plane_name.empty() && frame.instance_runtime.empty()) {
    interval = std::chrono::seconds(10);
    frame.adaptive_reason = "idle-no-plane";
  } else if (std::ranges::any_of(frame.instance_runtime, [](const auto& status) {
               return !status.ready || status.runtime_phase == "starting" ||
                      status.runtime_phase == "deploying" || status.runtime_phase == "loading";
             })) {
    interval = std::chrono::seconds(1);
    frame.adaptive_reason = "plane-changing";
  } else if (!frame.instance_runtime.empty()) {
    interval = std::chrono::seconds(5);
    frame.adaptive_reason = "stable-runtime";
  }
  frame.adaptive_interval_ms = static_cast<int>(interval.count());
  return interval;
}

}  // namespace naim::hostd
