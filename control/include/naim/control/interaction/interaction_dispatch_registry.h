#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "naim/control/interaction/interaction_dispatch_queue.h"
#include "naim/state/models.h"

namespace naim::controller {

// The dispatch queues of the planes. The queue of a plane follows
// interaction.dispatch of its desired state: a changed mode or size makes a
// new queue; permits of the old queue stay valid until they end.
class InteractionDispatchRegistry final {
 public:
  static InteractionDispatchRegistry& Instance();

  // The queue of the plane, or nullptr when its dispatch is off.
  std::shared_ptr<InteractionDispatchQueue> ForPlane(const naim::DesiredState& state);
  // The queue that the last ForPlane call of the plane gave, or nullptr.
  std::shared_ptr<InteractionDispatchQueue> Find(const std::string& plane_name) const;

  static InteractionDispatchMode ParseMode(const std::string& mode);

 private:
  mutable std::mutex mutex_;
  std::map<std::string, std::shared_ptr<InteractionDispatchQueue>> queues_;
};

}  // namespace naim::controller
