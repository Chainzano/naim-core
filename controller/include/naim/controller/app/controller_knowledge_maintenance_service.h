#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>

namespace naim::controller {

class ControllerKnowledgeMaintenanceService final {
 public:
  struct Schedule {
    std::chrono::milliseconds recalculation_interval{std::chrono::hours(1)};
    std::chrono::milliseconds cleanup_delay{std::chrono::minutes(5)};
  };

  using MaintenanceTask = std::function<void()>;

  ControllerKnowledgeMaintenanceService(
      std::filesystem::path controller_db_path,
      MaintenanceTask recalculate_usage_indexes,
      MaintenanceTask clean_unused_data,
      Schedule schedule);
  ~ControllerKnowledgeMaintenanceService();

  ControllerKnowledgeMaintenanceService(
      const ControllerKnowledgeMaintenanceService&) = delete;
  ControllerKnowledgeMaintenanceService& operator=(
      const ControllerKnowledgeMaintenanceService&) = delete;

  bool Start();
  void Stop();
  [[nodiscard]] bool owns_lease() const;

 private:
  bool TryAcquireLease();
  void ReleaseLease();
  bool WaitFor(std::chrono::milliseconds duration);
  void Run();

  std::filesystem::path lock_path_;
  MaintenanceTask recalculate_usage_indexes_;
  MaintenanceTask clean_unused_data_;
  Schedule schedule_;
  std::atomic<bool> stop_requested_{false};
  mutable std::mutex lifecycle_mutex_;
  std::mutex wait_mutex_;
  std::condition_variable wait_cv_;
  std::thread worker_;
  int lock_fd_ = -1;
};

}  // namespace naim::controller
