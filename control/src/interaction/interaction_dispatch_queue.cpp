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

InteractionDispatchError::InteractionDispatchError(std::string error_code,
                                                   int http_status)
    : std::runtime_error(error_code),
      code(std::move(error_code)),
      status(http_status) {}

InteractionDispatchQueue::Permit::Permit(std::shared_ptr<Domain> domain,
                                         std::shared_ptr<State> state,
                                         Entry ticket, std::int64_t wait_ms)
    : state_(std::move(state)),
      domain_(std::move(domain)),
      ticket_(std::move(ticket)),
      wait_ms_(wait_ms) {}

InteractionDispatchQueue::Permit::~Permit() { Release(); }

void InteractionDispatchQueue::Permit::Release() {
  std::lock_guard released(release_mutex_);
  if (!state_) return;
  auto state = std::move(state_);
  {
    std::lock_guard lock(domain_->mutex);
    --state->active;
    if (ticket_->request_class != InteractionRequestClass::Interactive) {
      --state->active_non_interactive;
    } else {
      const auto until = Clock::now() + std::chrono::seconds(4);
      for (const auto& device : ticket_->placement) {
        domain_->quiet_until.at(device) = until;
      }
    }
    domain_->running.remove(ticket_);
  }
  domain_->changed.notify_all();
}

InteractionDispatchQueue::InteractionDispatchQueue(
    InteractionDispatchMode mode, int capacity, std::shared_ptr<Domain> domain,
    std::vector<std::string> resources)
    : domain_(std::move(domain)) {
  Configure(mode, capacity, std::move(resources));
}

void InteractionDispatchQueue::Configure(InteractionDispatchMode mode,
                                         int capacity,
                                         std::vector<std::string> resources) {
  capacity = std::clamp(capacity, 1, kMaxCapacity);
  {
    std::lock_guard lock(domain_->mutex);
    if (state_->capacity == capacity && state_->mode == mode &&
        state_->resources == resources)
      return;
    state_->mode = mode;
    state_->capacity = capacity;
    state_->resources = std::move(resources);
    state_->higher_class_run = 0;
  }
  domain_->changed.notify_all();
}

bool InteractionDispatchQueue::HasFreeSlot(
    const State& state, InteractionRequestClass request_class) {
  const auto capacity = static_cast<std::size_t>(state.capacity);
  if (state.active >= capacity) {
    return false;
  }
  // The last slot of a priority queue is kept for the user.
  if (state.mode == InteractionDispatchMode::InteractivePriority &&
      capacity > 1 && request_class != InteractionRequestClass::Interactive) {
    return state.active_non_interactive + 1 < capacity;
  }
  return true;
}

InteractionDispatchQueue::Entry InteractionDispatchQueue::SelectNext(
    const State& state, bool skip_background) {
  auto& waiting = state.waiting;
  if (waiting.empty()) {
    return {};
  }
  if (state.mode != InteractionDispatchMode::InteractivePriority) {
    return HasFreeSlot(state, waiting.front()->request_class) ? waiting.front()
                                                              : nullptr;
  }
  // The oldest ticket of the highest waiting class.
  auto best = waiting.begin();
  for (auto it = waiting.begin(); it != waiting.end(); ++it) {
    if (Rank((*it)->request_class) < Rank((*best)->request_class)) {
      best = it;
    }
  }
  // After three grants to a higher class, the oldest lower ticket goes first.
  const auto lower =
      std::find_if(waiting.begin(), waiting.end(), [&](const auto& ticket) {
        return (!skip_background ||
                ticket->request_class != InteractionRequestClass::Background) &&
               Rank(ticket->request_class) > Rank((*best)->request_class);
      });
  if (lower != waiting.end() && state.higher_class_run >= 3 &&
      HasFreeSlot(state, (*lower)->request_class)) {
    return *lower;
  }
  if (HasFreeSlot(state, (*best)->request_class)) {
    return *best;
  }
  return {};
}

bool InteractionDispatchQueue::ResourcesReady(const Entry& ticket,
                                              Clock::time_point now) const {
  const auto& resources = ticket->lane->resources;
  if (ticket->request_class != InteractionRequestClass::Background ||
      ticket->lane->mode != InteractionDispatchMode::InteractivePriority ||
      resources.empty())
    return true;

  // Limit deferral under continuous traffic. The plane slot limit and
  // reservation still apply after aging.
  const bool aged =
      !ticket->idle_only && now - ticket->started >= std::chrono::seconds(30);
  const auto overlaps = [&](const auto& placement) {
    return std::any_of(
        placement.begin(), placement.end(), [&](const auto& device) {
          return std::find(resources.begin(), resources.end(), device) !=
                 resources.end();
        });
  };
  if (!aged) {
    for (const auto& device : resources) {
      const auto idle = domain_->quiet_until.find(device);
      if (idle != domain_->quiet_until.end() && idle->second > now)
        return false;
    }
  }
  for (const auto& other : domain_->running) {
    if (!overlaps(other->placement)) continue;
    if (!aged && other->request_class == InteractionRequestClass::Interactive)
      return false;
    if (other->request_class == InteractionRequestClass::Background &&
        other->lane != ticket->lane)
      return false;
  }
  return aged ||
         std::none_of(domain_->waiting.begin(), domain_->waiting.end(),
                      [&](const auto& other) {
                        return other->lane != ticket->lane &&
                               other->request_class ==
                                   InteractionRequestClass::Interactive &&
                               overlaps(other->lane->resources);
                      });
}

bool InteractionDispatchQueue::CanStart(const Entry& ticket,
                                        Clock::time_point now) const {
  auto selected = SelectNext(*state_);
  if (!selected) return false;
  if (selected->request_class != InteractionRequestClass::Background ||
      state_->mode != InteractionDispatchMode::InteractivePriority ||
      state_->resources.empty())
    return selected == ticket;

  // Do not let a deferred fairness grant block a foreground request.
  if (!ResourcesReady(selected, now)) {
    return ticket->request_class != InteractionRequestClass::Background &&
           SelectNext(*state_, true) == ticket;
  }
  // Serve the oldest eligible lane on a shared device. Skip a lane that
  // is blocked on another device in its placement.
  for (const auto& other : domain_->waiting) {
    if (other == selected) break;
    if (other->lane == state_.get() ||
        other->request_class != InteractionRequestClass::Background ||
        SelectNext(*other->lane) != other)
      continue;
    const auto& devices = other->lane->resources;
    if (std::any_of(state_->resources.begin(), state_->resources.end(),
                    [&](const auto& key) {
                      return std::find(devices.begin(), devices.end(), key) !=
                             devices.end();
                    }) &&
        ResourcesReady(other, now)) {
      return ticket->request_class != InteractionRequestClass::Background &&
             SelectNext(*state_, true) == ticket;
    }
  }
  return selected == ticket;
}

std::shared_ptr<InteractionDispatchQueue::Permit>
InteractionDispatchQueue::Acquire(
    InteractionRequestClass request_class,
    std::chrono::steady_clock::time_point deadline,
    const std::function<void()>& check_cancelled, BackgroundPolicy policy) {
  const auto started = std::chrono::steady_clock::now();
  const auto ticket =
      std::make_shared<Ticket>(Ticket{request_class,
                                      state_.get(),
                                      started,
                                      policy == BackgroundPolicy::IdleOnly,
                                      {}});
  auto state = state_;
  std::unique_lock lock(domain_->mutex);
  if (state->mode == InteractionDispatchMode::Off) return {};
  // A background burst must not fill the last waiting position.
  const bool reserve =
      state->mode == InteractionDispatchMode::InteractivePriority &&
      request_class != InteractionRequestClass::Interactive;
  if (state->waiting.size() >= kMaxWaiting - (reserve ? 1 : 0)) {
    throw InteractionDispatchError("interaction_queue_full", 429);
  }
  state->waiting.push_back(ticket);
  try {
    domain_->waiting.push_back(ticket);
    for (;;) {
      lock.unlock();
      check_cancelled();
      lock.lock();
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        throw InteractionDispatchError("interaction_queue_timeout", 504);
      }
      if (state->mode == InteractionDispatchMode::Off) {
        std::erase(state->waiting, ticket);
        domain_->waiting.remove(ticket);
        lock.unlock();
        domain_->changed.notify_all();
        return {};
      }
      if (CanStart(ticket, now)) {
        ticket->placement = state->resources;
        if (request_class == InteractionRequestClass::Interactive) {
          for (const auto& device : ticket->placement)
            domain_->quiet_until.try_emplace(device);
        }
        const bool interactive =
            request_class == InteractionRequestClass::Interactive;
        // Allocate before changing state, so allocation failure leaves no
        // occupied permit and the waiting ticket is removed below.
        auto permit = std::make_shared<Permit>(
            domain_, state, ticket,
            std::chrono::duration_cast<std::chrono::milliseconds>(now - started)
                .count());
        const bool lower_waiting =
            std::any_of(state->waiting.begin(), state->waiting.end(),
                        [&](const auto& other) {
                          return other != ticket && Rank(other->request_class) >
                                                        Rank(request_class);
                        });
        std::erase(state->waiting, ticket);
        domain_->running.splice(domain_->running.end(), domain_->waiting,
                                std::find(domain_->waiting.begin(),
                                          domain_->waiting.end(), ticket));
        ++state->active;
        if (!interactive) {
          ++state->active_non_interactive;
        }
        state->higher_class_run =
            lower_waiting ? std::min(3U, state->higher_class_run + 1) : 0;
        lock.unlock();
        domain_->changed.notify_all();
        return permit;
      }
      domain_->changed.wait_until(
          lock, std::min(deadline, now + std::chrono::milliseconds(25)));
    }
  } catch (...) {
    if (!lock.owns_lock()) {
      lock.lock();
    }
    std::erase(state->waiting, ticket);
    domain_->waiting.remove(ticket);
    lock.unlock();
    domain_->changed.notify_all();
    throw;
  }
}

InteractionDispatchQueue::Snapshot InteractionDispatchQueue::Inspect() const {
  std::lock_guard lock(domain_->mutex);
  const auto& lane = *state_;
  Snapshot result{lane.capacity, lane.active, lane.waiting.size(), 0, "none"};
  if (lane.waiting.empty()) return result;
  const auto now = Clock::now();
  result.oldest_wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              now - lane.waiting.front()->started)
                              .count();
  if (const auto next = SelectNext(lane)) {
    result.reason = CanStart(next, now) ? "ready" : "device_or_quiet_interval";
  } else {
    result.reason = lane.active >= static_cast<std::size_t>(lane.capacity)
                        ? "capacity"
                        : "interactive_reserve";
  }
  return result;
}

InteractionDispatchMode InteractionDispatchQueue::mode() const {
  std::lock_guard lock(domain_->mutex);
  return state_->mode;
}

int InteractionDispatchQueue::capacity() const {
  std::lock_guard lock(domain_->mutex);
  return state_->capacity;
}

std::size_t InteractionDispatchQueue::Pending() const {
  std::lock_guard lock(domain_->mutex);
  return state_->waiting.size();
}

std::size_t InteractionDispatchQueue::Active() const {
  std::lock_guard lock(domain_->mutex);
  return state_->active;
}

}  // namespace naim::controller
