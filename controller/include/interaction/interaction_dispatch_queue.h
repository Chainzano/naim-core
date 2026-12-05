#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

namespace naim::controller {

enum class InteractionDispatchMode { Off, Fifo, InteractivePriority };

// The priority class of one model request. The user is interactive, an agent
// office orchestrator is orchestrator, and agent workers and other jobs are
// background.
enum class InteractionRequestClass { Interactive, Orchestrator, Background };

class InteractionDispatchError : public std::runtime_error {
 public:
  InteractionDispatchError(std::string code, int status);
  const std::string code;
  const int status;
};

// Admits at most `capacity` model generations of one plane at the same time.
// In InteractivePriority mode a waiting request of a higher class starts
// first, a lower class starts after three higher grants in a row, and one
// slot of a queue with more than one slot stays free for interactive work.
class InteractionDispatchQueue {
  struct Ticket {
    InteractionRequestClass request_class;
  };
  struct State {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::shared_ptr<Ticket>> waiting;
    std::size_t active = 0;
    std::size_t active_non_interactive = 0;
    unsigned higher_class_run = 0;
  };

 public:
  class Permit {
   public:
    Permit(std::shared_ptr<State> state, bool interactive, std::int64_t wait_ms);
    ~Permit();
    Permit(const Permit&) = delete;
    Permit& operator=(const Permit&) = delete;
    void Release();
    std::int64_t wait_ms() const { return wait_ms_; }

   private:
    std::mutex release_mutex_;
    std::shared_ptr<State> state_;
    bool interactive_;
    std::int64_t wait_ms_;
  };

  static constexpr std::size_t kMaxWaiting = 32;
  static constexpr int kMaxCapacity = 64;

  explicit InteractionDispatchQueue(InteractionDispatchMode mode, int capacity = 1);

  std::shared_ptr<Permit> Acquire(
      InteractionRequestClass request_class,
      std::chrono::steady_clock::time_point deadline,
      const std::function<void()>& check_cancelled = [] {});
  std::size_t Pending() const;
  std::size_t Active() const;
  InteractionDispatchMode mode() const { return mode_; }
  int capacity() const { return capacity_; }

 private:
  // The waiting ticket that may start next, or end() when no ticket may start.
  std::deque<std::shared_ptr<Ticket>>::iterator SelectNext(State& state) const;
  bool HasFreeSlot(const State& state, InteractionRequestClass request_class) const;

  InteractionDispatchMode mode_;
  int capacity_;
  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace naim::controller
