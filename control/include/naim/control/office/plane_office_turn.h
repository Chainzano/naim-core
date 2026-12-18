#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

#include "naim/control/office/office_transport.h"

namespace naim::controller {

// The turn of a role that an application asks for in a managed model call.
struct OfficeTurnRequest {
  std::string role;
  std::string title;
  std::string origin;
};

class OfficeTurnError final : public std::runtime_error {
 public:
  OfficeTurnError(int status, std::string code, const std::string& message, bool retryable);
  int status() const { return status_; }
  const std::string& code() const { return code_; }
  bool retryable() const { return retryable_; }

 private:
  int status_;
  std::string code_;
  bool retryable_;
};

// A turn of a role on the task board of the plane office. The constructor
// waits until an agent of the office takes the turn: roles with a lower
// priority number go first. While the model call runs, the turn renews its
// lease. Finish() ends the turn; a turn that is not finished is cancelled
// when it is destroyed. The end of a turn does not depend on the client
// connection, and a failed end request is sent again: an end that does not
// reach the office keeps an office agent until the lease expires.
// A plane without an office gives an inactive turn, and the call runs as
// before. The constructor throws OfficeTurnError when the office refuses the
// role, does not answer, or gives no turn in `wait_limit`.
class PlaneOfficeTurn final {
 public:
  static constexpr auto kRenewInterval = std::chrono::seconds(10);
  static constexpr auto kPollInterval = std::chrono::seconds(1);
  static constexpr int kWaitSliceMs = 20000;
  static constexpr int kReleaseAttempts = 3;
  static constexpr auto kReleaseBackoff = std::chrono::milliseconds(200);
  static constexpr auto kReleaseTime = std::chrono::seconds(2);

  PlaneOfficeTurn(OfficeTransport& transport,
                  const OfficeTurnRequest& request,
                  std::chrono::milliseconds wait_limit);
  ~PlaneOfficeTurn();
  PlaneOfficeTurn(const PlaneOfficeTurn&) = delete;
  PlaneOfficeTurn& operator=(const PlaneOfficeTurn&) = delete;

  bool active() const { return !task_id_.empty(); }
  const std::string& task_id() const { return task_id_; }
  void Finish(bool ok, const std::string& reason);

  // A role name that the office accepts, or an empty string.
  static std::string NormalizeRole(const std::string& value);
  // True for a plane-scoped service (a service account or an external
  // subject of a service). Only these callers ask for a turn of a role.
  static bool ServiceCaller(const std::string& owner_kind);
  // Printable ASCII text of at most `max_size` characters.
  static std::string CleanText(const std::string& value, std::size_t max_size);

 private:
  void WaitForLease(std::chrono::milliseconds wait_limit);
  void Cancel();
  void Release(const std::string& action, const std::string& body);
  void StopRenewal();
  void RenewLoop();

  OfficeTransport& transport_;
  std::string task_id_;
  std::string lease_id_;
  bool ended_ = false;
  std::mutex mutex_;
  std::condition_variable stop_changed_;
  bool stop_ = false;
  std::thread renewal_;
};

}  // namespace naim::controller
