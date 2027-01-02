#include "naim/control/interaction/interaction_dispatch_queue.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace naim::controller {

namespace {

constexpr auto kIdleStartDelay = std::chrono::milliseconds(500);
constexpr auto kInteractiveQuietTime = std::chrono::seconds(4);
constexpr auto kLongBackgroundQuietTime = std::chrono::seconds(20);
constexpr auto kBackgroundAge = std::chrono::seconds(30);
constexpr auto kLearnedBackgroundAge = std::chrono::seconds(45);
constexpr auto kIncompleteBackgroundRun = std::chrono::seconds(10);
constexpr auto kIncompleteBackgroundHistory = std::chrono::minutes(10);
constexpr auto kFairServiceQuantum = std::chrono::milliseconds(250);
constexpr auto kFairHistory = std::chrono::seconds(30);
constexpr auto kFairMaxMeasuredService = std::chrono::seconds(30);

std::int64_t WeightedService(std::int64_t elapsed_ms, double weight) {
  return static_cast<std::int64_t>(std::ceil(static_cast<double>(elapsed_ms) / weight));
}

bool Overlaps(const std::vector<std::string>& left,
              const std::vector<std::string>& right) {
  return std::any_of(left.begin(), left.end(), [&](const auto& device) {
    return std::find(right.begin(), right.end(), device) != right.end();
  });
}

bool OverlapsAnyPlacement(const std::vector<std::string>& devices,
                          const std::vector<std::vector<std::string>>& placements) {
  return std::ranges::any_of(placements, [&](const auto& placement) {
    return Overlaps(placement, devices);
  });
}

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

void InteractionDispatchQueue::Permit::RecordIncomplete(Clock::time_point observed_at) {
  std::lock_guard released(release_mutex_);
  if (!state_) return;
  {
    std::lock_guard lock(domain_->mutex);
    if (state_->mode != InteractionDispatchMode::InteractivePriority ||
        ticket_->background_cost_class == 0 ||
        !HasAged(ticket_, ticket_->granted) ||
        observed_at - ticket_->started < kLearnedBackgroundAge ||
        observed_at - ticket_->granted < kIncompleteBackgroundRun)
      return;
    state_->incomplete_background[ticket_->background_cost_class] =
        std::max(state_->incomplete_background[ticket_->background_cost_class],
                 observed_at + kIncompleteBackgroundHistory);
    domain_->state_changed_at = Clock::now();
  }
  domain_->changed.notify_all();
}

bool InteractionDispatchQueue::Permit::HasExclusiveWork(const std::vector<std::string>& devices) const {
  return std::any_of(domain_->running.begin(), domain_->running.end(),
                     [&](const auto& other) {
                       return other != ticket_ && (other->idle_only || other->exclusive) &&
                              Overlaps(other->placement, devices);
                     });
}

std::vector<std::string> InteractionDispatchQueue::Permit::ReplicasWithExclusiveWork(
    const std::map<std::string, std::vector<std::string>>& replicas) {
  std::lock_guard released(release_mutex_);
  std::vector<std::string> blocked;
  if (!state_) return blocked;
  std::lock_guard lock(domain_->mutex);
  for (const auto& [replica, devices] : replicas) {
    if (HasExclusiveWork(devices)) blocked.push_back(replica);
  }
  return blocked;
}

bool InteractionDispatchQueue::Permit::BindReplica(
    const std::string& replica, const std::vector<std::string>& devices, bool observe) {
  auto selected = replica;
  auto placement = observe ? std::vector<std::string>{} : devices;
  std::lock_guard released(release_mutex_);
  if (!state_ || replica.empty() || devices.empty()) return false;
  {
    std::lock_guard lock(domain_->mutex);
    if (state_->mode == InteractionDispatchMode::Off) return false;
    if (!ticket_->replica.empty()) return ticket_->replica == replica;
    if (!std::all_of(devices.begin(), devices.end(), [&](const auto& device) {
          return std::find(ticket_->placement.begin(), ticket_->placement.end(), device) !=
                 ticket_->placement.end();
        }))
      return false;
    if (HasExclusiveWork(devices)) return false;
    if (!observe) ticket_->placement = std::move(placement);
    ticket_->replica = std::move(selected);
    domain_->state_changed_at = Clock::now();
  }
  domain_->changed.notify_all();
  return true;
}

bool InteractionDispatchQueue::Permit::CanClaimReplica(const std::string& replica) {
  std::lock_guard released(release_mutex_);
  if (!state_ || replica.empty()) return false;
  std::lock_guard lock(domain_->mutex);
  return state_->mode != InteractionDispatchMode::Off && ticket_->replica == replica;
}

std::vector<std::string> InteractionDispatchQueue::Permit::Devices() {
  std::lock_guard released(release_mutex_);
  if (!state_) return {};
  std::lock_guard lock(domain_->mutex);
  return ticket_->placement;
}

void InteractionDispatchQueue::Permit::Release() {
  std::lock_guard released(release_mutex_);
  if (!state_) return;
  auto state = std::move(state_);
  {
    std::lock_guard lock(domain_->mutex);
    const auto now = Clock::now();
    const bool interactive =
        ticket_->request_class == InteractionRequestClass::Interactive;
    --state->active;
    if (!interactive) {
      --state->active_non_interactive;
    }
    if (interactive || ticket_->idle_only) {
      auto& activity = ticket_->plane.empty() ? state->activity
                                             : domain_->plane_activity.at(ticket_->plane);
      if (interactive) activity.interactive_quiet_until = now + kInteractiveQuietTime;
      if (interactive || ticket_->placement.empty())
        activity.long_background_quiet_until = now + kLongBackgroundQuietTime;
      if (ticket_->idle_only)
        activity.compact_background_quiet_until = now + kLongBackgroundQuietTime;
    }
    state->idle_only_until = now + kIdleStartDelay;
    for (const auto& device : ticket_->placement) {
      auto& quiet = domain_->quiet_periods.at(device);
      quiet.idle_only_until = now + kIdleStartDelay;
      if (ticket_->idle_only) quiet.long_background_until = now + kLongBackgroundQuietTime;
      if (interactive) {
        quiet.background_until = now + kInteractiveQuietTime;
      }
    }
    if (ticket_->fair_epoch == domain_->fair_epoch) {
      const auto service = std::min(now - ticket_->granted,
          std::chrono::duration_cast<Clock::duration>(kFairMaxMeasuredService));
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(service).count();
      for (const auto& [device, weight] : ticket_->fair_devices) {
        auto& service_by_class = domain_->device_service.at(device).at(ticket_->plane);
        const bool used_device = std::find(ticket_->placement.begin(),
            ticket_->placement.end(), device) != ticket_->placement.end();
        const auto actual = used_device ? std::max<std::int64_t>(1, elapsed) : 0;
        service_by_class[Rank(ticket_->request_class)] +=
            WeightedService(actual, weight) - WeightedService(kFairServiceQuantum.count(), weight);
      }
    }
    domain_->running.remove(ticket_);
    if (domain_->running.empty() && domain_->waiting.empty()) {
      domain_->device_service.clear();
    }
    domain_->state_changed_at = Clock::now();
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
                                         std::vector<std::string> resources,
                                         std::string plane,
                                         bool plane_wide_idle,
                                         std::map<std::string, double> device_weights) {
  capacity = std::clamp(capacity, 1, kMaxCapacity);
  {
    std::lock_guard lock(domain_->mutex);
    if (state_->capacity == capacity && state_->mode == mode &&
        state_->resources == resources && state_->plane == plane &&
        state_->plane_wide_idle == plane_wide_idle &&
        state_->device_weights == device_weights)
      return;
    state_->mode = mode;
    state_->capacity = capacity;
    state_->resources = std::move(resources);
    state_->plane = std::move(plane);
    state_->plane_wide_idle = plane_wide_idle;
    state_->device_weights = std::move(device_weights);
    state_->higher_class_run = 0;
    domain_->state_changed_at = Clock::now();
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
    const State& state, Clock::time_point now, bool skip_background,
    bool reserve_for_aged) const {
  if (state.mode == InteractionDispatchMode::Off) {
    return {};
  }
  const auto eligible = [&](const Entry& ticket) {
    return (!skip_background ||
            ticket->request_class != InteractionRequestClass::Background) &&
           HasFreeSlot(state, ticket->request_class) &&
           PlacementReady(ticket) &&
           (ResourcesReady(ticket, now) ||
            (reserve_for_aged && HasAged(ticket, now) &&
             !IsLongBackground(ticket, now)));
  };
  if (state.mode == InteractionDispatchMode::Fifo) {
    // An idle-only request can wait for a later interactive request to run.
    // Keep FIFO order among all other requests.
    for (const auto& ticket : state.waiting) {
      if (eligible(ticket)) {
        return ticket;
      }
      if (!ticket->idle_only) {
        break;
      }
    }
    return {};
  }
  Entry best;
  for (const auto& ticket : state.waiting) {
    if (eligible(ticket) &&
        (!best || Rank(ticket->request_class) < Rank(best->request_class))) {
      best = ticket;
    }
  }
  if (best && state.higher_class_run >= 3) {
    const auto lower = std::find_if(
        state.waiting.begin(), state.waiting.end(), [&](const auto& ticket) {
          return Rank(ticket->request_class) > Rank(best->request_class) &&
                 eligible(ticket);
        });
    if (lower != state.waiting.end()) {
      return *lower;
    }
  }
  return best;
}

bool InteractionDispatchQueue::HasAged(const Entry& ticket,
                                       Clock::time_point now) {
  return !ticket->idle_only &&
         ticket->request_class == InteractionRequestClass::Background &&
         now - ticket->started >= kBackgroundAge;
}

bool InteractionDispatchQueue::HasRecentIncompleteBackground(const Entry& ticket,
                                                             Clock::time_point now) {
  return ticket->lane->mode == InteractionDispatchMode::InteractivePriority &&
         ticket->request_class == InteractionRequestClass::Background &&
         !ticket->idle_only && ticket->background_cost_class != 0 &&
         ticket->lane->incomplete_background[ticket->background_cost_class] > now;
}

bool InteractionDispatchQueue::IsLongBackground(const Entry& ticket, Clock::time_point now) {
  return ticket->lane->mode == InteractionDispatchMode::InteractivePriority &&
         ticket->request_class == InteractionRequestClass::Background && !ticket->idle_only &&
         (ticket->exclusive || HasRecentIncompleteBackground(ticket, now));
}

bool InteractionDispatchQueue::SameGroup(const Entry& ticket, const Entry& other) {
  return ticket->lane == other->lane ||
         (!ticket->lane->plane.empty() && ticket->lane->plane ==
             (other->plane.empty() ? other->lane->plane : other->plane));
}

InteractionDispatchQueue::PlaneActivity InteractionDispatchQueue::ActivityFor(
    const State& state) const {
  if (state.plane.empty()) return state.activity;
  const auto found = domain_->plane_activity.find(state.plane);
  return found == domain_->plane_activity.end() ? PlaneActivity{} : found->second;
}

InteractionDispatchQueue::Clock::time_point InteractionDispatchQueue::LongBackgroundQuietUntil(
    const State& state) const {
  auto until = ActivityFor(state).long_background_quiet_until;
  for (const auto& device : state.resources) {
    const auto quiet = domain_->quiet_periods.find(device);
    if (quiet != domain_->quiet_periods.end())
      until = std::max(until, quiet->second.long_background_until);
  }
  return until;
}

InteractionDispatchQueue::Clock::time_point InteractionDispatchQueue::CompactBackgroundQuietUntil(
    const State& state) const {
  return std::max(LongBackgroundQuietUntil(state), ActivityFor(state).compact_background_quiet_until);
}

bool InteractionDispatchQueue::HasWaitingIdleOnly(const Entry& ticket, Clock::time_point now) const {
  return std::ranges::any_of(domain_->waiting, [&](const auto& other) {
    return other->idle_only && other->lane->mode != InteractionDispatchMode::Off &&
           other->deadline > now &&
           (!other->blocked_devices || PlacementReady(other)) &&
           Overlaps(ticket->lane->resources, other->lane->resources);
  });
}

bool InteractionDispatchQueue::ResourcesReady(const Entry& ticket,
                                              Clock::time_point now) const {
  const auto& lane = *ticket->lane;
  const auto& resources = lane.resources;
  const bool long_background = IsLongBackground(ticket, now);
  const bool compact_background = ticket->compact_no_wait &&
      lane.mode == InteractionDispatchMode::InteractivePriority;
  // A prior accepted operation may still be running after its HTTP client
  // disconnected. Do not start a job that needs quiet until the ledger
  // confirms completion, even if a different replica is available.
  if ((long_background || compact_background) && ticket->blocked_devices &&
      Overlaps(resources, *ticket->blocked_devices)) return false;
  if (!ticket->admission && std::ranges::any_of(domain_->running, [&](const auto& running) {
        return running->exclusive && (resources.empty() ? SameGroup(ticket, running)
                                                        : Overlaps(resources, running->placement));
      })) return false;
  const bool background_on_device =
      ticket->request_class == InteractionRequestClass::Background &&
      lane.mode == InteractionDispatchMode::InteractivePriority &&
      (!resources.empty() || long_background || compact_background);
  if (!ticket->idle_only && !background_on_device) {
    return true;
  }
  if (ticket->idle_only) {
    const bool shares_interactive_placement = lane.plane_wide_idle && ticket->admission &&
        OverlapsAnyPlacement(resources, ticket->admission->interactive_placements);
    // The opening delay and the intervals after an arrival and after a
    // release all run concurrently.
    const auto start_delay = shares_interactive_placement ? kInteractiveQuietTime : kIdleStartDelay;
    if (now - ticket->enqueued < start_delay || lane.active != 0 ||
        (shares_interactive_placement && ActivityFor(lane).interactive_arrival_quiet_until > now) ||
        lane.idle_only_until > now || !KeepsInteractiveReplica(ticket))
      return false;
  }
  const bool pause_plane = long_background || compact_background ||
                           (ticket->idle_only && lane.plane_wide_idle && !lane.plane.empty());
  if (pause_plane) {
    const auto quiet_until = compact_background ? CompactBackgroundQuietUntil(lane)
        : long_background ? LongBackgroundQuietUntil(lane)
                          : ActivityFor(lane).interactive_quiet_until;
    if (quiet_until > now) return false;
    if (std::any_of(domain_->running.begin(), domain_->running.end(), [&](const auto& other) {
          return SameGroup(ticket, other) &&
                 other->request_class == InteractionRequestClass::Interactive;
        }))
      return false;
  }

  // Aging can bypass the interactive quiet period for ordinary background
  // work. Idle-only work always waits for a quiet device.
  const bool aged = HasAged(ticket, now) && !long_background && !compact_background;
  if (!aged) {
    for (const auto& device : resources) {
      const auto quiet = domain_->quiet_periods.find(device);
      if (quiet != domain_->quiet_periods.end() &&
          (quiet->second.background_until > now ||
           (ticket->idle_only && quiet->second.idle_only_until > now))) {
        return false;
      }
    }
  }
  for (const auto& other : domain_->running) {
    if (long_background && other->exclusive && SameGroup(ticket, other)) return false;
    if (compact_background && other->idle_only && SameGroup(ticket, other)) return false;
    if (!Overlaps(other->placement, resources)) {
      continue;
    }
    if (ticket->idle_only || long_background || (compact_background && other->idle_only) ||
        (!aged && other->request_class == InteractionRequestClass::Interactive) ||
        (other->request_class == InteractionRequestClass::Background &&
         other->lane != ticket->lane)) {
      return false;
    }
  }
  // Reserve the first suitable pause for a queued idle-only operation.
  // The pending operation still has to meet its own idle and ledger gates.
  if ((long_background || compact_background) && HasWaitingIdleOnly(ticket, now)) return false;
  return aged ||
         std::none_of(domain_->waiting.begin(), domain_->waiting.end(),
                      [&](const auto& other) {
                        return other != ticket &&
                               other->lane->mode != InteractionDispatchMode::Off &&
                               other->request_class == InteractionRequestClass::Interactive &&
                               ((ticket->idle_only && other->lane == ticket->lane) ||
                                (pause_plane && SameGroup(ticket, other)) ||
                                (other->lane != ticket->lane &&
                                 Overlaps(other->lane->resources, resources)));
                      });
}

bool InteractionDispatchQueue::PlacementReady(const Entry& ticket) const {
  if (!ticket->admission) return true;
  if (!ticket->blocked_devices) return false;
  if (std::ranges::find(*ticket->blocked_devices, "*") != ticket->blocked_devices->end())
    return false;
  return std::ranges::any_of(ticket->admission->placements, [&](const auto& devices) {
    const bool any_device = std::ranges::find(devices, "*") != devices.end();
    if (any_device ? !ticket->blocked_devices->empty() : Overlaps(devices, *ticket->blocked_devices))
      return false;
    return std::none_of(domain_->running.begin(), domain_->running.end(),
                        [&](const auto& running) {
                          return (running->idle_only || running->exclusive) &&
                                 (any_device || Overlaps(running->placement, devices));
                        });
  });
}

bool InteractionDispatchQueue::KeepsInteractiveReplica(const Entry& ticket) const {
  if (!ticket->admission || ticket->admission->interactive_placements.empty()) return true;
  const auto& placements = ticket->admission->interactive_placements;
  const auto& resources = ticket->lane->resources;
  const auto covers_model = [&](const auto& devices) {
    return OverlapsAnyPlacement(devices, placements);
  };
  if (!covers_model(resources)) return true;
  const bool ledger_holds_replica = ticket->blocked_devices &&
                                    covers_model(*ticket->blocked_devices);
  const bool long_background_active = std::ranges::any_of(domain_->running, [&](const auto& other) {
    return other->exclusive && SameGroup(ticket, other) && covers_model(other->placement);
  });
  if (!ledger_holds_replica && !long_background_active) return true;
  // Keep a complete replica placement available. Counting individual devices
  // can overstate capacity when one replica requires multiple devices.
  return std::ranges::any_of(placements, [&](const auto& placement) {
    if (Overlaps(placement, resources) ||
        (ticket->blocked_devices && Overlaps(placement, *ticket->blocked_devices)))
      return false;
    return std::ranges::none_of(domain_->running, [&](const auto& other) {
      return (other->idle_only || other->exclusive) && Overlaps(placement, other->placement);
    });
  });
}

bool InteractionDispatchQueue::CanStart(const Entry& ticket,
                                        Clock::time_point now,
                                        bool apply_cross_plane_fairness) const {
  const auto fair = [&] {
    return !apply_cross_plane_fairness || HasFairTurn(ticket, now);
  };
  const auto selected = SelectNext(*state_, now);
  if (!selected) {
    return false;
  }
  if (state_->resources.empty() ||
      (!selected->idle_only &&
       (selected->request_class != InteractionRequestClass::Background ||
        state_->mode != InteractionDispatchMode::InteractivePriority))) {
    return selected == ticket && fair();
  }
  for (const auto& other : domain_->waiting) {
    if (other == selected) {
      break;
    }
    if (other->lane == state_.get() ||
        other->request_class != InteractionRequestClass::Background ||
        !Overlaps(state_->resources, other->lane->resources)) {
      continue;
    }
    // A younger lane can use a free device while an older lane waits for
    // another device. After aging, let the older lane collect all its
    // devices before starting another overlapping background request.
    const bool preserve_order = state_->plane.empty() || other->lane->plane.empty() ||
        state_->plane == other->lane->plane || HasAged(other, now) || other->idle_only;
    if (preserve_order && SelectNext(*other->lane, now, false, true) == other) {
      return ticket->request_class != InteractionRequestClass::Background &&
             SelectNext(*state_, now, true) == ticket && fair();
    }
  }
  return selected == ticket && fair();
}

bool InteractionDispatchQueue::HasFairTurn(const Entry& ticket, Clock::time_point now) const {
  const auto& lane = *ticket->lane;
  if (lane.plane.empty() || lane.resources.empty() || HasAged(ticket, now)) return true;
  const bool history_expired = now - domain_->fair_epoch >= kFairHistory;
  const auto rank = Rank(ticket->request_class);
  const auto service = [&](const std::string& device, const std::string& plane) {
    if (history_expired) return std::int64_t{0};
    const auto ledger = domain_->device_service.find(device);
    if (ledger == domain_->device_service.end()) return std::int64_t{0};
    const auto account = ledger->second.find(plane);
    return account == ledger->second.end() ? std::int64_t{0} : account->second[rank];
  };

  const auto score = [&](const Entry& entry) {
    // Each contender is compared once against a common score on all
    // of its devices. A pairwise device score could form a cycle.
    std::int64_t result = 0;
    for (const auto& device : entry->lane->resources) {
      result = std::max(result, service(device, entry->lane->plane));
    }
    return result;
  };
  const auto own_score = score(ticket);
  for (const auto& other : domain_->waiting) {
    if (other == ticket || other->request_class != ticket->request_class ||
        other->lane->plane.empty() || other->lane->plane == lane.plane ||
        !Overlaps(lane.resources, other->lane->resources) ||
        SelectNext(*other->lane, now) != other) continue;
    const auto other_score = score(other);
    if (HasAged(other, now) || other_score < own_score ||
        (other_score == own_score && other->started < ticket->started)) return false;
  }
  return true;
}

std::map<std::string, double> InteractionDispatchQueue::ContestedDevices(
    const Entry& ticket) const {
  std::map<std::string, double> devices;
  const auto& lane = *ticket->lane;
  if (lane.plane.empty()) return devices;
  for (const auto& device : lane.resources) {
    if (std::any_of(domain_->waiting.begin(), domain_->waiting.end(), [&](const Entry& other) {
          const auto& peer = *other->lane;
          return other->request_class == ticket->request_class && !peer.plane.empty() &&
                 peer.plane != lane.plane && peer.mode != InteractionDispatchMode::Off &&
                 std::find(peer.resources.begin(), peer.resources.end(), device) !=
                     peer.resources.end();
        })) {
      const auto configured = lane.device_weights.find(device);
      const double weight = configured != lane.device_weights.end() &&
          std::isfinite(configured->second)
          ? std::clamp(configured->second, 0.001, 1.0) : 1.0;
      devices.emplace(device, weight);
    }
  }
  return devices;
}

std::shared_ptr<InteractionDispatchQueue::Permit>
InteractionDispatchQueue::Acquire(
    InteractionRequestClass request_class,
    std::chrono::steady_clock::time_point deadline,
    const std::function<void()>& check_cancelled, BackgroundPolicy policy,
    std::chrono::milliseconds prior_wait, DecisionMetrics* metrics,
    const AdmissionCheck& admission, bool no_wait) {
  if (metrics) {
    *metrics = {};
    metrics->background_cost_class = admission.background_cost_class;
    metrics->background_input_tokens_estimate = admission.background_input_tokens_estimate;
  }
  auto state = state_;
  std::unique_lock lock(domain_->mutex);
  if (state->mode == InteractionDispatchMode::Off) return {};
  // A background burst must not fill the last waiting position.
  const bool reserve =
      state->mode == InteractionDispatchMode::InteractivePriority &&
      request_class != InteractionRequestClass::Interactive;
  if (state->waiting.size() >= kMaxWaiting - (reserve ? 1 : 0)) {
    throw InteractionDispatchError(no_wait ? "interaction_background_deferred"
                                           : "interaction_queue_full", 429);
  }
  const auto enqueued = Clock::now();
  const auto max_wait = std::chrono::duration_cast<std::chrono::milliseconds>(
      Clock::duration::max() / 2);
  const auto started =
      enqueued - std::clamp(prior_wait, std::chrono::milliseconds{0}, max_wait);
  const auto ticket = std::make_shared<Ticket>(Ticket{
      request_class, state.get(), started, enqueued, deadline, policy == BackgroundPolicy::IdleOnly,
      {}, {}, {}, {}, {}, {}, admission.blocked_devices ? &admission : nullptr, {},
      std::min(admission.background_cost_class,
               static_cast<unsigned>(state->incomplete_background.size() - 1)),
      admission.exclusive,
      no_wait && state->mode == InteractionDispatchMode::InteractivePriority &&
          request_class == InteractionRequestClass::Background &&
          admission.background_cost_class == 1 && policy != BackgroundPolicy::IdleOnly});
  const auto by_started = [](const Entry& left, const Entry& right) {
    return left->started < right->started;
  };
  const auto lane_position = std::upper_bound(
      state->waiting.begin(), state->waiting.end(), ticket, by_started);
  state->waiting.insert(lane_position, ticket);
  try {
    const auto domain_position = std::upper_bound(
        domain_->waiting.begin(), domain_->waiting.end(), ticket, by_started);
    domain_->waiting.insert(domain_position, ticket);
    if (request_class == InteractionRequestClass::Interactive) {
      auto& activity = state->plane.empty() ? state->activity : domain_->plane_activity[state->plane];
      activity.interactive_arrival_quiet_until = enqueued + kInteractiveQuietTime;
      activity.compact_background_quiet_until = enqueued + kLongBackgroundQuietTime;
    }
    domain_->state_changed_at = Clock::now();
    for (;;) {
      const auto before_check = domain_->state_changed_at;
      lock.unlock();
      check_cancelled();
      std::optional<std::vector<std::string>> blocked;
      if (ticket->admission) blocked = admission.blocked_devices();
      lock.lock();
      const auto now = std::chrono::steady_clock::now();
      if (metrics && HasRecentIncompleteBackground(ticket, now))
        metrics->learned_background = true;
      if (metrics && IsLongBackground(ticket, now)) {
        metrics->isolated_background = true;
        if (LongBackgroundQuietUntil(*state) > now)
          metrics->waited_for_long_background_quiet = true;
      }
      if (metrics && ticket->compact_no_wait && CompactBackgroundQuietUntil(*state) > now)
        metrics->compact_background_quiet = true;
      // A release can publish a quarantine between the snapshot and the lock.
      // Sample again before a grant if the scheduler changed in that window.
      const bool current = !ticket->admission || domain_->state_changed_at == before_check;
      if (current && ticket->blocked_devices != blocked) {
        ticket->blocked_devices = std::move(blocked);
        domain_->state_changed_at = now;
      }
      if (now >= deadline) {
        if (metrics && state->mode != InteractionDispatchMode::Off &&
            domain_->state_changed_at < deadline) {
          const auto last_eligible_time = deadline - Clock::duration{1};
          metrics->same_snapshot_eligible = CanStart(ticket, last_eligible_time);
          metrics->decision_time += Clock::now() - now;
          metrics->baseline_eligible = CanStart(ticket, last_eligible_time, false);
        }
        throw InteractionDispatchError("interaction_queue_timeout", 504);
      }
      if (state->mode == InteractionDispatchMode::Off) {
        std::erase(state->waiting, ticket);
        domain_->waiting.remove(ticket);
        domain_->state_changed_at = Clock::now();
        lock.unlock();
        domain_->changed.notify_all();
        return {};
      }
      const bool ready = current && CanStart(ticket, now);
      if (metrics) metrics->decision_time += Clock::now() - now;
      if (ready) {
        ticket->exclusive = IsLongBackground(ticket, now);
        ticket->admission = nullptr;
        ticket->blocked_devices.reset();
        ticket->placement = state->resources;
        ticket->plane = state->plane;
        ticket->granted = now;
        if (now - domain_->fair_epoch >= kFairHistory) {
          domain_->fair_epoch = now;
          domain_->device_service.clear();
        }
        ticket->fair_epoch = domain_->fair_epoch;
        ticket->fair_devices = ContestedDevices(ticket);
        for (const auto& [device, weight] : ticket->fair_devices) {
          domain_->device_service[device].try_emplace(ticket->plane);
        }
        if (!ticket->plane.empty()) domain_->plane_activity.try_emplace(ticket->plane);
        for (const auto& device : ticket->placement) {
          domain_->quiet_periods.try_emplace(device);
        }
        const bool interactive =
            request_class == InteractionRequestClass::Interactive;
        // Allocate before changing state, so allocation failure leaves no
        // occupied permit and the waiting ticket is removed below.
        auto permit = std::make_shared<Permit>(
            domain_, state, ticket,
            std::chrono::duration_cast<std::chrono::milliseconds>(now - started)
                .count());
        for (const auto& [device, weight] : ticket->fair_devices) {
          auto& service_by_class = domain_->device_service.at(device).at(ticket->plane);
          service_by_class[Rank(request_class)] +=
              WeightedService(kFairServiceQuantum.count(), weight);
        }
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
        domain_->state_changed_at = Clock::now();
        lock.unlock();
        domain_->changed.notify_all();
        return permit;
      }
      if (no_wait)
        throw InteractionDispatchError("interaction_background_deferred", 429);
      if (!current) continue;
      domain_->changed.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(25)));
    }
  } catch (...) {
    if (!lock.owns_lock()) {
      lock.lock();
    }
    std::erase(state->waiting, ticket);
    domain_->waiting.remove(ticket);
    domain_->state_changed_at = Clock::now();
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
  if (const auto next = SelectNext(lane, now)) {
    result.reason = CanStart(next, now) ? "ready" : "device_or_quiet_interval";
  } else if (lane.active >= static_cast<std::size_t>(lane.capacity)) {
    result.reason = "capacity";
  } else if (std::any_of(lane.waiting.begin(), lane.waiting.end(),
                         [&](const auto& ticket) {
                           return HasFreeSlot(lane, ticket->request_class);
                         })) {
    result.reason = "device_or_quiet_interval";
  } else {
    result.reason = "interactive_reserve";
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
