#pragma once

#include <chrono>
#include <condition_variable>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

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
 public:
  struct AdmissionCheck {
    std::vector<std::vector<std::string>> placements;
    std::function<std::vector<std::string>()> blocked_devices;
    unsigned background_cost_class = 0;
    bool exclusive = false;
    int background_input_tokens_estimate = 0;
    std::vector<std::vector<std::string>> interactive_placements{};
  };

 private:
  using Clock = std::chrono::steady_clock;
  struct State;
  struct Ticket {
    InteractionRequestClass request_class;
    State* lane;
    Clock::time_point started;
    Clock::time_point enqueued;
    Clock::time_point deadline;
    bool idle_only;
    // A grant keeps the actual placement even if the plane changes later.
    std::vector<std::string> placement;
    std::string replica;
    std::string plane;
    Clock::time_point granted{};
    std::map<std::string, double> fair_devices;
    Clock::time_point fair_epoch{};
    const AdmissionCheck* admission = nullptr;
    std::optional<std::vector<std::string>> blocked_devices;
    unsigned background_cost_class = 0;
    bool exclusive = false;
    bool compact_no_wait = false;
  };
  using Entry = std::shared_ptr<Ticket>;
  struct PlaneActivity {
    Clock::time_point interactive_arrival_quiet_until{};
    Clock::time_point interactive_quiet_until{};
    Clock::time_point long_background_quiet_until{};
    Clock::time_point compact_background_quiet_until{};
  };
  struct State {
    InteractionDispatchMode mode = InteractionDispatchMode::Off;
    int capacity = 0;
    std::vector<std::string> resources;
    std::string plane;
    bool plane_wide_idle = false;
    std::map<std::string, double> device_weights;
    std::deque<Entry> waiting;
    std::size_t active = 0;
    std::size_t active_non_interactive = 0;
    unsigned higher_class_run = 0;
    Clock::time_point idle_only_until{};
    std::array<Clock::time_point, 5> incomplete_background{};
    PlaneActivity activity;
  };

 public:
  // All lanes in one scheduler share a lock. A grant never holds one
  // device while waiting for a second device.
  class Domain {
    friend class InteractionDispatchQueue;
    std::mutex mutex;
    std::condition_variable changed;
    std::list<Entry> waiting;
    std::list<Entry> running;
    struct QuietPeriod {
      Clock::time_point idle_only_until{};
      Clock::time_point background_until{};
      Clock::time_point long_background_until{};
    };
    std::map<std::string, QuietPeriod> quiet_periods;
    std::map<std::string, PlaneActivity> plane_activity;
    // Only shared-device grants with a waiting peer use this ledger.
    using ServiceByClass = std::array<std::int64_t, 3>;
    std::map<std::string, std::map<std::string, ServiceByClass>> device_service;
    Clock::time_point fair_epoch{};
    Clock::time_point state_changed_at{};
  };

  class Permit {
   public:
    Permit(std::shared_ptr<Domain> domain, std::shared_ptr<State> state,
           Entry ticket, std::int64_t wait_ms);
    ~Permit();
    Permit(const Permit&) = delete;
    Permit& operator=(const Permit&) = delete;
    void Release();
    void RecordIncomplete(Clock::time_point observed_at = Clock::now());
    std::int64_t wait_ms() const { return wait_ms_; }
    // Starts with the conservative union. An authenticated callback can narrow
    // this grant before it sends work to one replica.
    bool BindReplica(const std::string& replica,
                     const std::vector<std::string>& devices, bool observe);
    bool CanClaimReplica(const std::string& replica);
    std::vector<std::string> Devices();
    std::vector<std::string> ReplicasWithExclusiveWork(
        const std::map<std::string, std::vector<std::string>>& devices);

   private:
    // The caller holds the domain lock.
    bool HasExclusiveWork(const std::vector<std::string>& devices) const;
    std::mutex release_mutex_;
    std::shared_ptr<State> state_;
    std::shared_ptr<Domain> domain_;
    Entry ticket_;
    std::int64_t wait_ms_;
  };

  static constexpr std::size_t kMaxWaiting = 32;
  static constexpr int kMaxCapacity = 64;

  explicit InteractionDispatchQueue(
      InteractionDispatchMode mode, int capacity = 1,
      std::shared_ptr<Domain> domain = std::make_shared<Domain>(),
      std::vector<std::string> resources = {});
  void Configure(InteractionDispatchMode mode, int capacity,
                 std::vector<std::string> resources, std::string plane = {},
                 bool plane_wide_idle = false,
                 std::map<std::string, double> device_weights = {});

  enum class BackgroundPolicy { AllowAging, IdleOnly };
  struct DecisionMetrics {
    std::chrono::steady_clock::duration decision_time{};
    bool learned_background = false;
    bool isolated_background = false;
    unsigned background_cost_class = 0;
    int background_input_tokens_estimate = 0;
    bool waited_for_long_background_quiet = false;
    bool compact_background_quiet = false;
    // Replay the final instant before the deadline when there has been no
    // scheduling state change since that instant.
    std::optional<bool> same_snapshot_eligible;
    // The same instant and hard policy with the cross-plane preference removed.
    std::optional<bool> baseline_eligible;
  };

  // Restored wait restores queue order. IdleOnly still waits from this enqueue.
  std::shared_ptr<Permit> Acquire(
      InteractionRequestClass request_class,
      std::chrono::steady_clock::time_point deadline,
      const std::function<void()>& check_cancelled = [] {},
      BackgroundPolicy policy = BackgroundPolicy::AllowAging,
      std::chrono::milliseconds prior_wait = {},
      DecisionMetrics* metrics = nullptr,
      const AdmissionCheck& admission = {{}, {}, 0, false, 0, {}},
      bool no_wait = false);
  struct Snapshot {
    int capacity;
    std::size_t active;
    std::size_t waiting;
    std::int64_t oldest_wait_ms;
    std::string reason;
  };
  Snapshot Inspect() const;
  std::size_t Pending() const;
  std::size_t Active() const;
  InteractionDispatchMode mode() const;
  int capacity() const;

 private:
  Entry SelectNext(const State& state, Clock::time_point now,
                   bool skip_background = false,
                   bool reserve_for_aged = false) const;
  static bool HasFreeSlot(const State& state,
                          InteractionRequestClass request_class);
  static bool HasAged(const Entry& ticket, Clock::time_point now);
  static bool HasRecentIncompleteBackground(const Entry& ticket, Clock::time_point now);
  static bool IsLongBackground(const Entry& ticket, Clock::time_point now);
  static bool SameGroup(const Entry& ticket, const Entry& other);
  PlaneActivity ActivityFor(const State& state) const;
  Clock::time_point LongBackgroundQuietUntil(const State& state) const;
  Clock::time_point CompactBackgroundQuietUntil(const State& state) const;
  bool PlacementReady(const Entry& ticket) const;
  bool KeepsInteractiveReplica(const Entry& ticket) const;
  bool HasWaitingIdleOnly(const Entry& ticket, Clock::time_point now) const;
  bool ResourcesReady(const Entry& ticket, Clock::time_point now) const;
  bool CanStart(const Entry& ticket, Clock::time_point now,
                bool apply_cross_plane_fairness = true) const;
  bool HasFairTurn(const Entry& ticket, Clock::time_point now) const;
  std::map<std::string, double> ContestedDevices(const Entry& ticket) const;

  std::shared_ptr<Domain> domain_;
  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace naim::controller
