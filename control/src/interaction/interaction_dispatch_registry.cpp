#include "naim/control/interaction/interaction_dispatch_registry.h"

namespace naim::controller {

InteractionDispatchRegistry& InteractionDispatchRegistry::Instance() {
  static InteractionDispatchRegistry registry;
  return registry;
}

InteractionDispatchMode InteractionDispatchRegistry::ParseMode(const std::string& mode) {
  if (mode == "fifo") {
    return InteractionDispatchMode::Fifo;
  }
  if (mode == "interactive_priority") {
    return InteractionDispatchMode::InteractivePriority;
  }
  return InteractionDispatchMode::Off;
}

std::shared_ptr<InteractionDispatchQueue> InteractionDispatchRegistry::ForPlane(
    const naim::DesiredState& state) {
  const auto* dispatch = state.interaction.has_value() && state.interaction->dispatch.has_value()
                             ? &*state.interaction->dispatch
                             : nullptr;
  const auto mode = dispatch ? ParseMode(dispatch->mode) : InteractionDispatchMode::Off;
  std::lock_guard lock(mutex_);
  if (mode == InteractionDispatchMode::Off) {
    queues_.erase(state.plane_name);
    return nullptr;
  }
  auto& queue = queues_[state.plane_name];
  if (!queue || queue->mode() != mode || queue->capacity() != dispatch->active_generations) {
    queue = std::make_shared<InteractionDispatchQueue>(mode, dispatch->active_generations);
  }
  return queue;
}

std::shared_ptr<InteractionDispatchQueue> InteractionDispatchRegistry::Find(
    const std::string& plane_name) const {
  std::lock_guard lock(mutex_);
  const auto found = queues_.find(plane_name);
  return found == queues_.end() ? nullptr : found->second;
}

}  // namespace naim::controller
