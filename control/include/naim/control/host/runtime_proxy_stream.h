#pragma once

#include <chrono>
#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/host/runtime_proxy_request.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// A request whose answer the node sends in parts while the runtime works. The
// parts are the bytes of the HTTP answer.
class RuntimeProxyStream final {
 public:
  // Puts the request into the queue of the node. Throws std::runtime_error for
  // a target that the node cannot reach.
  RuntimeProxyStream(const std::string& db_path, const RuntimeProxyRequest& request);

  // Waits for the next bytes. Empty at the end of the answer. Throws
  // std::runtime_error when the node failed, sent a wrong part or was too slow.
  std::string Read();
  // Ends the assignment. The node stops its request.
  void Close();

 private:
  // The bytes of the new parts.
  std::string NewBytes(const nlohmann::json& stream);

  naim::ControllerStore store_;
  int assignment_id_ = 0;
  std::chrono::steady_clock::time_point deadline_;
  std::uint64_t sequence_ = 0;
  std::size_t bytes_ = 0;
  bool closed_ = false;
  std::string last_progress_;
};

}  // namespace naim::controller
