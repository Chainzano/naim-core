#pragma once
#include <stop_token>

#include "naim/execution/hands_binding.h"
#include "naim/execution/json.h"
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace naim::execution {
struct LocalHandsLimits {
  std::size_t frame_bytes = 1024 * 1024;
  std::size_t connections = 16, workers = 4, blocking_workers = 4;
  std::chrono::milliseconds frame_timeout{30000};
  // Windows only: receives the process ID of each authenticated client
  // before its request runs. The workspace owner uses it to find its Heads.
  std::function<void(std::uint32_t)> client_process;
};

// One endpoint has one trusted Head identity and task binding. Peer identity
// comes from the kernel, not the request. Dispatch binds the verified product
// principal, current grant and task owner. Process waits and input use a
// separate bounded pool so that stop and state calls remain available.
class LocalHandsServer final {
public:
  using Dispatch = std::function<Json(const std::string &, const Json &)>;
  LocalHandsServer(std::filesystem::path endpoint, std::uint64_t head_uid,
                   std::string binding_id, Dispatch dispatch,
                   LocalHandsLimits limits = {});
#if defined(_WIN32)
  LocalHandsServer(std::filesystem::path endpoint, std::string head_sid,
                   std::string binding_id, Dispatch dispatch,
                   LocalHandsLimits limits = {});
#endif
  ~LocalHandsServer();
  LocalHandsServer(const LocalHandsServer &) = delete;
  LocalHandsServer &operator=(const LocalHandsServer &) = delete;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Each call authenticates the server UID and has one total deadline. A failed
// call never retries an effect. Use the original owner operation ID to observe
// or repeat an explicitly retained operation after a lost acknowledgement.
class LocalHandsClient final {
public:
  LocalHandsClient(std::filesystem::path endpoint, std::uint64_t hands_uid,
                   std::string binding_id,
                   std::size_t frame_bytes = 1024 * 1024);
#if defined(_WIN32)
  LocalHandsClient(std::filesystem::path endpoint, std::string hands_sid,
                   std::string binding_id,
                   std::size_t frame_bytes = 1024 * 1024);
#endif
  Json Call(const std::string &operation, const Json &request,
            std::chrono::milliseconds timeout, std::stop_token stop = {}) const;

private:
  std::filesystem::path endpoint_;
  std::uint64_t hands_uid_;
  std::string binding_id_;
  std::size_t frame_bytes_;
#if defined(_WIN32)
  std::string hands_sid_;
#endif
};
} // namespace naim::execution
