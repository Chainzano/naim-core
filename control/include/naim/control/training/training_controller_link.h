#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <string>

namespace naim::controller {

// Controller trust is separate from worker registration and worker sessions.
class TrainingControllerLink {
public:
  using Clock = std::function<std::int64_t()>;
  explicit TrainingControllerLink(const std::string &database,
                                  Clock clock = {});

  nlohmann::json PublicIdentity();
  nlohmann::json Approve(const nlohmann::json &peer, const std::string &actor);
  void Revoke(const std::string &fingerprint, const std::string &actor);
  nlohmann::json Peers() const;
  nlohmann::json Peer(const std::string &fingerprint) const;

  nlohmann::json Exchange(const std::string &fingerprint,
                          const nlohmann::json &payload);

  nlohmann::json Seal(const std::string &fingerprint,
                      const nlohmann::json &payload,
                      const std::string &request_nonce = {});
  nlohmann::json Open(const nlohmann::json &envelope,
                      const std::string &expected_request_nonce = {});

private:
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_{nullptr,
                                                         sqlite3_close};
  Clock clock_;
  std::string PrivateKey();
};

} // namespace naim::controller
