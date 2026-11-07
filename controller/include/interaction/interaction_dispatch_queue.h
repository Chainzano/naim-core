#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace naim::controller {
enum class InteractionDispatchMode { Off, Fifo, InteractivePriority };
class InteractionDispatchError : public std::runtime_error {
public:
  InteractionDispatchError(std::string code, int status)
      : std::runtime_error(code), code(std::move(code)), status(status) {}
  const std::string code;
  const int status;
};

class InteractionDispatchQueue {
  struct Ticket {
    bool interactive;
  };
  struct State {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::shared_ptr<Ticket>> waiting;
    bool active = false;
    unsigned interactive_run = 0;
  };

public:
  class Permit {
  public:
    Permit(std::shared_ptr<State> state, std::int64_t wait_ms)
        : state_(std::move(state)), wait_ms_(wait_ms) {}
    ~Permit() { Release(); }
    Permit(const Permit &) = delete;
    Permit &operator=(const Permit &) = delete;
    void Release() {
      std::lock_guard released(release_mutex_);
      if (!state_)
        return;
      auto state = std::move(state_);
      {
        std::lock_guard lock(state->mutex);
        state->active = false;
      }
      state->changed.notify_all();
    }
    std::int64_t wait_ms() const { return wait_ms_; }

  private:
    std::mutex release_mutex_;
    std::shared_ptr<State> state_;
    std::int64_t wait_ms_;
  };
  explicit InteractionDispatchQueue(InteractionDispatchMode mode)
      : mode_(mode) {}
  std::shared_ptr<Permit> Acquire(
      bool interactive, std::chrono::steady_clock::time_point deadline,
      const std::function<void()> &check_cancelled = [] {}) {
    if (mode_ == InteractionDispatchMode::Off)
      return {};
    const auto started = std::chrono::steady_clock::now();
    const auto ticket = std::make_shared<Ticket>(Ticket{interactive});
    auto state = state_;
    std::unique_lock lock(state->mutex);
    if (state->waiting.size() >= 32)
      throw InteractionDispatchError("interaction_queue_full", 429);
    state->waiting.push_back(ticket);
    try {
      for (;;) {
        lock.unlock();
        check_cancelled();
        lock.lock();
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
          throw InteractionDispatchError("interaction_queue_timeout", 504);
        auto next = state->waiting.begin();
        if (mode_ == InteractionDispatchMode::InteractivePriority) {
          const auto user =
              std::find_if(next, state->waiting.end(),
                           [](const auto &t) { return t->interactive; });
          const auto background =
              std::find_if(next, state->waiting.end(),
                           [](const auto &t) { return !t->interactive; });
          if (user != state->waiting.end() &&
              (background == state->waiting.end() ||
               state->interactive_run < 3))
            next = user;
          else if (background != state->waiting.end())
            next = background;
        }
        if (!state->active && next != state->waiting.end() && *next == ticket) {
          // Allocate before changing state, so allocation failure leaves no
          // occupied permit and the waiting ticket is removed below.
          auto permit = std::make_shared<Permit>(
              state, std::chrono::duration_cast<std::chrono::milliseconds>(
                         now - started)
                         .count());
          state->waiting.erase(next);
          state->active = true;
          state->interactive_run =
              interactive ? std::min(3U, state->interactive_run + 1) : 0;
          return permit;
        }
        state->changed.wait_until(
            lock, std::min(deadline, now + std::chrono::milliseconds(25)));
      }
    } catch (...) {
      if (!lock.owns_lock())
        lock.lock();
      std::erase(state->waiting, ticket);
      lock.unlock();
      state->changed.notify_all();
      throw;
    }
  }
  std::size_t Pending() const {
    std::lock_guard lock(state_->mutex);
    return state_->waiting.size();
  }

private:
  InteractionDispatchMode mode_;
  std::shared_ptr<State> state_ = std::make_shared<State>();
};
} // namespace naim::controller
