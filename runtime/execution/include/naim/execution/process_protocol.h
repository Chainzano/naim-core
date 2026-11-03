#pragma once
#include "naim/execution/json.h"
#include "naim/execution/process_sessions.h"

namespace naim::execution {
struct ProcessProtocolLimits {
  std::size_t part_bytes = 256 * 1024;
  std::size_t snapshot_bytes = 32 * 1024 * 1024;
  std::size_t snapshots = 8;
  std::chrono::milliseconds snapshot_idle{60000};
};
bool is_process_session_operation(std::string_view operation);

// The authenticated route supplies the principal and checks its current grant
// on every call. No request can select admission, environment or private paths.
// Keep this adapter with its process owner, independently of connected views.
class ProcessProtocol final {
public:
  explicit ProcessProtocol(ProcessSessions &owner,
                           ProcessProtocolLimits limits = {});
  ~ProcessProtocol();
  ProcessProtocol(const ProcessProtocol &) = delete;
  ProcessProtocol &operator=(const ProcessProtocol &) = delete;
  Json Call(const std::string &principal, const std::string &operation,
            const Json &request);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace naim::execution
