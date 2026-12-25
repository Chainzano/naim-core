#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <vector>
#include <utility>

namespace naim::controller {

class TrainingBudgetConflict : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

// Integer GPU-milliseconds are durable. Live observations consume part of a
// reservation; they do not add a second charge to the same allocation.
class TrainingBudgetLedger {
public:
  using Clock = std::function<std::int64_t()>;
  explicit TrainingBudgetLedger(const std::string &path, Clock clock = {});
  nlohmann::json Create(const std::string &name, double limit_hours,
                        int owner_user_id, int creator_user_id);
  nlohmann::json CreateForRun(const std::string &name, double limit_hours,
                              int owner_user_id, int creator_user_id,
                              const std::string &run_id);
  nlohmann::json RunUsage(const std::string &run_id, double limit_hours);
  std::int64_t AvailableForRun(const std::string &budget_id,
                              const std::string &run_id, double limit_hours);
  nlohmann::json List(int user_id, bool administrator);
  nlohmann::json Read(const std::string &id);
  nlohmann::json Increase(const std::string &id, double limit_hours,
                          int actor_user_id = 0);
  nlohmann::json History(const std::string &id);
  nlohmann::json Reserve(const std::string &budget_id,
                         const std::string &request_key,
                         const std::string &run_id, const std::string &job_id,
                         const std::string &node, int gpu_count,
                         std::int64_t maximum_gpu_ms);
  nlohmann::json ReserveGroup(
      const std::string &budget_id, const std::string &request_key,
      const std::string &run_id, const std::string &job_id,
      const std::vector<std::pair<std::string, int>> &members,
      std::int64_t gpu_ms_per_device);
  nlohmann::json ReserveLoraPair(const std::string &budget_id,
                                const std::string &request_key,
                                const std::string &run_id,
                                const std::string &job_id,
                                const std::string &primary,
                                const std::string &peer,
                                std::int64_t gpu_ms_per_node);
  nlohmann::json Lease(const std::string &id);
  std::optional<nlohmann::json> FindReservation(const std::string &request_key);
  nlohmann::json Leases(const std::string &budget_id);
  void RenewQueued(const std::string &id, int assignment_id,
                   const std::string &node, const std::string &job_id);
  nlohmann::json Activate(const std::string &id, int assignment_id,
                          const std::string &node);
  nlohmann::json Observe(const std::string &id, int assignment_id,
                         std::int64_t observed_gpu_ms);
  nlohmann::json Settle(const std::string &id, int assignment_id,
                        std::int64_t actual_gpu_ms,
                        const std::string &receipt_id);
  nlohmann::json ReleaseUnstarted(const std::string &id, int assignment_id,
                                  const std::string &node,
                                  const std::string &receipt_id);
  void CancelQueued(const std::string &id);
  void ExpireQueued();

private:
  nlohmann::json ReserveInsideTransaction(const std::string &budget_id,
                                          const std::string &request_key,
                                          const std::string &run_id,
                                          const std::string &job_id,
                                          const std::string &node, int gpu_count,
                                          std::int64_t maximum_gpu_ms);
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_{nullptr,
                                                         sqlite3_close};
  Clock clock_;
};

} // namespace naim::controller
