#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "naim/control/interaction/interaction_dispatch_queue.h"
#include "naim/state/models.h"

namespace naim::controller {

// Each plane, including a model member, has its own queue. The queues share
// scheduling state for the physical resources on which the models run.
class InteractionDispatchRegistry final {
 public:
  static InteractionDispatchRegistry& Instance();

  // The queue of the plane, or nullptr when its dispatch is off.
  std::shared_ptr<InteractionDispatchQueue> ForPlane(const naim::DesiredState& state);
  // The most recently configured queue of the plane, or nullptr if off or unknown.
  std::shared_ptr<InteractionDispatchQueue> Find(const std::string& plane_name) const;

  bool IsDisabled(const std::string& plane_name) const;
  static bool IsModelApp(const std::string& method, const std::string& path);
  static bool IsImageGeneration(const std::string& method, const std::string& path);
  std::shared_ptr<InteractionDispatchQueue> ForImageApp(const DesiredState& state,
                                                       const std::string& name);
  std::shared_ptr<InteractionDispatchQueue> ForVoice(const DesiredState& state,
                                                     InstanceRole role);
  static bool IsVoiceWork(InstanceRole role, const std::string& method,
                          const std::string& path);

  static InteractionDispatchMode ParseMode(const std::string& mode);

 private:
  std::shared_ptr<InteractionDispatchQueue> ConfigureLane(
      const std::string& key, InteractionDispatchMode mode, int capacity,
      std::vector<std::string> resources);
  mutable std::mutex mutex_;
  std::shared_ptr<InteractionDispatchQueue::Domain> domain_ =
      std::make_shared<InteractionDispatchQueue::Domain>();
  std::map<std::string, std::shared_ptr<InteractionDispatchQueue>> queues_;
};

}  // namespace naim::controller
