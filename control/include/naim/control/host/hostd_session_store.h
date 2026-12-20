#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <sqlite3.h>
#include <string>

namespace naim::controller {
struct HostdSession {
  std::string token, node, client, epoch, key_fingerprint, expires_at;
  std::int64_t request_sequence = 0;
  std::int64_t response_sequence = 0;
};

class HostdSessionStore {
public:
  explicit HostdSessionStore(const std::string &database);
  // The state of the node does not change here: the node can refuse the session.
  // The first heartbeat makes it connected.
  HostdSession Open(const std::string &node, const std::string &public_key,
                    const std::string &client, bool rotate,
                    const std::string &now, const std::string &expires_at);
  std::optional<HostdSession> Authenticate(const std::string &node,
                                           const std::string &token,
                                           const std::string &now);
  void UpdateHeartbeat(const HostdSession &session, const std::string &state,
                       const std::string &message, const std::string &now,
                       const std::string &expires_at);
  // Without `storage_role` the choice of the operator stays.
  void UpdateInventory(const HostdSession &session, const std::string &role,
                       const std::string &reason, const std::string &now,
                       const std::string &capabilities,
                       std::optional<bool> storage_role);
  void ConsumeRequest(const HostdSession &session, std::int64_t sequence,
                      const std::string &now, const std::string &expires_at);
  std::int64_t NextResponse(const HostdSession &session,
                            const std::string &now);

private:
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_{nullptr,
                                                         sqlite3_close};
};
} // namespace naim::controller
