#pragma once

#include <memory>
#include <string>
#include <vector>

#include "naim/control/interaction/interaction_dispatch_queue.h"

namespace naim::controller {

// One row per device. The owner token is a process identity, never an HTTP
// credential. Older owners and requests with unknown outcomes block reuse.
class ActiveDeviceDispatch final {
 public:
  ActiveDeviceDispatch(std::string path, std::string plane, int generation,
                       std::string executor,
                       std::shared_ptr<InteractionDispatchQueue::Permit> permit,
                       const std::string& capability = {},
                       std::vector<std::string> fallback_devices = {});
  ~ActiveDeviceDispatch();
  ActiveDeviceDispatch(const ActiveDeviceDispatch&) = delete;
  ActiveDeviceDispatch& operator=(const ActiveDeviceDispatch&) = delete;

  // Call at the point of transport handoff. Exact routes insert at claim.
  void Start();
  // Call only after a complete response or confirmed termination.
  void Complete() noexcept;

  static std::vector<std::string> BlockedDevices(const std::string& path);
  static InteractionDispatchQueue::AdmissionCheck WaitForDevices(
      const std::string& path, std::vector<std::vector<std::string>> placements,
      const std::string& lane, const std::string& request_id);
  static bool Claim(const std::string& path, const std::string& plane, int generation,
                    const std::string& replica, const std::string& capability,
                    const std::string& nonce, const std::string& digest,
                    const std::vector<std::string>& devices,
                    const std::function<bool()>& check_permit);
  static void Finish(const std::string& path, const std::string& plane,
                     const std::string& replica, const std::string& capability,
                     const std::string& nonce, const std::string& digest);

 private:
  std::string path_;
  std::string plane_;
  std::string executor_;
  int generation_;
  std::shared_ptr<InteractionDispatchQueue::Permit> permit_;
  std::vector<std::string> fallback_devices_;
  std::string id_;
  bool exact_ = false;
  bool pending_ = false;
};

}  // namespace naim::controller
