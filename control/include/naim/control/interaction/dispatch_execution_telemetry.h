#pragma once

#include "naim/runtime/scheduling_telemetry.h"
#include "naim/state/models.h"

namespace naim::controller {

class DispatchExecutionTelemetry {
 public:
  DispatchExecutionTelemetry(
      const std::vector<std::pair<std::string, std::string>>& headers,
      const std::string& plane, std::string_view workload, const InstanceSpec* instance)
      : request_id_(ReadSchedulingRequestId(headers)),
        plane_(plane),
        workload_(workload),
        instance_(instance) {}

  ~DispatchExecutionTelemetry() { Report(0, false); }

  void Report(int status, bool answered) noexcept {
    if (request_id_.empty() || reported_) return;
    reported_ = true;
    try {
      using namespace std::chrono;
      nlohmann::json event{
          {"event", "execution"},
          {"request_id", request_id_},
          {"plane", plane_},
          {"workload", workload_},
          {"outcome", answered ? "answered" : "no_runtime_answer"},
          {"status", status},
          {"actual_finish_ms", duration_cast<milliseconds>(steady_clock::now() - start_).count()},
      };
      if (instance_) {
        event["node"] = instance_->node_name;
        event["replica"] = instance_->name;
        event["devices"] = nlohmann::json::array();
        if (instance_->gpu_device && !instance_->gpu_device->empty()) {
          event["devices"].push_back(*instance_->gpu_device);
        }
      }
      LogSchedulingEvent(event);
    } catch (...) {
      // The result takes precedence over observational telemetry.
    }
  }

 private:
  std::string request_id_;
  const std::string& plane_;
  std::string_view workload_;
  const InstanceSpec* instance_;
  bool reported_ = false;
  std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

}  // namespace naim::controller
