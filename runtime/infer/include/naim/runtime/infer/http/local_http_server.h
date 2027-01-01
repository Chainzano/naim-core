#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <exception>
#include <optional>
#include <string>
#include <thread>

#include "naim/core/bounded_http_socket.h"
#include "naim/runtime/infer/http/infer_http_types.h"
#include "naim/runtime/infer/platform/infer_signal_service.h"
#include "naim/runtime/infer/runtime/infer_runtime_types.h"
#include "naim/runtime/infer/runtime/llama_library_engine.h"
#include "naim/runtime/infer/runtime/replica_affinity_router.h"

namespace naim::infer {

namespace runtime_support {

std::optional<SimpleResponse> LocalHttpFailureResponse(
    std::exception_ptr error, bool response_started);

}  // namespace runtime_support

class LocalHttpServer final {
 public:
  LocalHttpServer(
      std::string host,
      int port,
      std::string service_name,
      const RuntimeConfig& config,
      LlamaLibraryEngine* engine,
      const InferSignalService& signal_service,
      bool dynamic_upstream = false,
      std::optional<UpstreamTarget> upstream = std::nullopt,
      bool llama_server_worker = false);
  ~LocalHttpServer();

  LocalHttpServer(const LocalHttpServer&) = delete;
  LocalHttpServer& operator=(const LocalHttpServer&) = delete;

  void Start();
  void Stop();
  bool Running() const { return running_.load(); }

 private:
  void AcceptLoop();
  void HandleClient(int client_fd) noexcept;
  void ServeClient(int client_fd, bool& response_started);
  void ReleaseExpiredDispatchPlans(bool all = false);

  std::string host_;
  int port_ = 0;
  std::string service_name_;
  RuntimeConfig config_;
  LlamaLibraryEngine* engine_ = nullptr;
  const InferSignalService& signal_service_;
  bool dynamic_upstream_ = false;
  std::optional<UpstreamTarget> upstream_;
  std::thread worker_;
  bool llama_server_worker_ = false;
  std::atomic<bool> render_first_{false};
  std::atomic<bool> running_{false};
  naim::core::ActiveConnectionLimiter connection_limiter_{64};
  // Drain replica clients before destroying routing and lease records.
  std::mutex clients_mutex_;
  std::condition_variable clients_done_;
  std::set<int> clients_;
  ReplicaAffinityRouter affinity_router_;
  struct DispatchPlan {
    std::string upstream;
    std::string replica;
    std::string digest;
    std::string nonce;
    std::uint64_t ticket;
    ReplicaAffinityRouter::RouteEstimate estimate;
    ReplicaAffinityRouter::SlotStates live;
    std::size_t eligible;
    std::int64_t probe_ms;
    std::chrono::steady_clock::time_point expires;
  };
  std::mutex dispatch_plans_mutex_;
  std::map<std::string, DispatchPlan> dispatch_plans_;
  int listen_fd_ = -1;
};

}  // namespace naim::infer
