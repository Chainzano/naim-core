#include "naim/control/interaction/interaction_dispatch_queue.h"

#include <algorithm>
#include <utility>

namespace naim::controller {

namespace {

int Rank(InteractionRequestClass request_class) {
  switch (request_class) {
    case InteractionRequestClass::Interactive:
      return 0;
    case InteractionRequestClass::Orchestrator:
      return 1;
    case InteractionRequestClass::Background:
      return 2;
  }
  return 2;
}

}  // namespace

InteractionDispatchError::InteractionDispatchError(std::string error_code, int http_status)
    : std::runtime_error(error_code), code(std::move(error_code)), status(http_status) {}

InteractionDispatchQueue::Permit::Permit(std::shared_ptr<State> state,
                                         bool interactive,
                                         std::int64_t wait_ms)
    : state_(std::move(state)), interactive_(interactive), wait_ms_(wait_ms) {}

InteractionDispatchQueue::Permit::~Permit() { Release(); }

void InteractionDispatchQueue::Permit::Release() {
  std::lock_guard released(release_mutex_);
  if (!state_) {
    return;
  }
  auto state = std::move(state_);
  {
    std::lock_guard lock(state->mutex);
    --state->active;
    if (!interactive_) {
      --state->active_non_interactive;
    }
  }
  state->changed.notify_all();
}

InteractionDispatchQueue::InteractionDispatchQueue(InteractionDispatchMode mode, int capacity)
    : mode_(mode), capacity_(std::clamp(capacity, 1, kMaxCapacity)) {}

bool InteractionDispatchQueue::HasFreeSlot(const State& state,
                                           InteractionRequestClass request_class) const {
  const auto capacity = static_cast<std::size_t>(capacity_);
  if (state.active >= capacity) {
    return false;
  }
  // The last slot of a priority queue is kept for the user.
  if (mode_ == InteractionDispatchMode::InteractivePriority && capacity > 1 &&
      request_class != InteractionRequestClass::Interactive) {
    return state.active_non_interactive + 1 < capacity;
  }
  return true;
}

std::deque<std::shared_ptr<InteractionDispatchQueue::Ticket>>::iterator
InteractionDispatchQueue::SelectNext(State& state) const {
  auto& waiting = state.waiting;
  if (waiting.empty()) {
    return waiting.end();
  }
  if (mode_ != InteractionDispatchMode::InteractivePriority) {
    return HasFreeSlot(state, waiting.front()->request_class) ? waiting.begin()
                                                               : waiting.end();
  }
  // The oldest ticket of the highest waiting class.
  auto best = waiting.begin();
  for (auto it = waiting.begin(); it != waiting.end(); ++it) {
    if (Rank((*it)->request_class) < Rank((*best)->request_class)) {
      best = it;
    }
  }
  // After three grants to a higher class, the oldest lower ticket goes first.
  const auto lower = std::find_if(waiting.begin(), waiting.end(), [&](const auto& ticket) {
    return Rank(ticket->request_class) > Rank((*best)->request_class);
  });
  if (lower != waiting.end() && state.higher_class_run >= 3 &&
      HasFreeSlot(state, (*lower)->request_class)) {
    return lower;
  }
  if (HasFreeSlot(state, (*best)->request_class)) {
    return best;
  }
  return waiting.end();
}

std::shared_ptr<InteractionDispatchQueue::Permit> InteractionDispatchQueue::Acquire(
    InteractionRequestClass request_class,
    std::chrono::steady_clock::time_point deadline,
    const std::function<void()>& check_cancelled) {
  if (mode_ == InteractionDispatchMode::Off) {
    return {};
  }
  const auto started = std::chrono::steady_clock::now();
  const auto ticket = std::make_shared<Ticket>(Ticket{request_class});
  auto state = state_;
  std::unique_lock lock(state->mutex);
  if (state->waiting.size() >= kMaxWaiting) {
    throw InteractionDispatchError("interaction_queue_full", 429);
  }
  state->waiting.push_back(ticket);
  try {
    for (;;) {
      lock.unlock();
      check_cancelled();
      lock.lock();
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        throw InteractionDispatchError("interaction_queue_timeout", 504);
      }
      const auto next = SelectNext(*state);
      if (next != state->waiting.end() && *next == ticket) {
        const bool interactive = request_class == InteractionRequestClass::Interactive;
        // Allocate before changing state, so allocation failure leaves no
        // occupied permit and the waiting ticket is removed below.
        auto permit = std::make_shared<Permit>(
            state, interactive,
            std::chrono::duration_cast<std::chrono::milliseconds>(now - started).count());
        const bool lower_waiting =
            std::any_of(state->waiting.begin(), state->waiting.end(), [&](const auto& other) {
              return other != ticket && Rank(other->request_class) > Rank(request_class);
            });
        state->waiting.erase(next);
        ++state->active;
        if (!interactive) {
          ++state->active_non_interactive;
        }
        state->higher_class_run = lower_waiting ? std::min(3U, state->higher_class_run + 1) : 0;
        lock.unlock();
        state->changed.notify_all();
        return permit;
      }
      state->changed.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(25)));
    }
  } catch (...) {
    if (!lock.owns_lock()) {
      lock.lock();
    }
    std::erase(state->waiting, ticket);
    lock.unlock();
    state->changed.notify_all();
    throw;
  }
}

std::size_t InteractionDispatchQueue::Pending() const {
  std::lock_guard lock(state_->mutex);
  return state_->waiting.size();
}

std::size_t InteractionDispatchQueue::Active() const {
  std::lock_guard lock(state_->mutex);
  return state_->active;
}

}  // namespace naim::controller
