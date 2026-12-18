#pragma once

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/core/bounded_http_socket.h"
#include "naim/core/platform_compat.h"
#include "naim/runtime/office/office_config.h"
#include "naim/runtime/office/office_model.h"
#include "naim/runtime/office/office_reflection_tools.h"
#include "naim/runtime/office/office_scheduler.h"
#include "naim/runtime/office/office_store.h"

namespace naim::office {

struct OfficeRuntimeConfig {
  std::string plane_name = "unknown";
  std::string instance_name = "office-unknown";
  std::string node_name = "unknown";
  std::string control_root;
  std::string controller_url = "http://controller.internal:18080";
  std::string plane_runtime_token;
  std::filesystem::path db_path = "/naim/private/office.sqlite";
  std::filesystem::path status_path = "/naim/private/office-runtime-status.json";
  std::filesystem::path ready_path = "/tmp/naim-ready";
  std::string listen_host = "0.0.0.0";
  int port = 18160;
  OfficeConfig office;
};

// The HTTP API of the plane office. The controller sends the requests of
// /api/v1/planes/<plane>/office to /v1/office of this server.
class OfficeServer final {
 public:
  OfficeServer(OfficeRuntimeConfig config, std::unique_ptr<OfficeModel> model,
               std::unique_ptr<OfficeReflectionTools> reflection_tools);
  ~OfficeServer();

  OfficeServer(const OfficeServer&) = delete;
  OfficeServer& operator=(const OfficeServer&) = delete;

  int Run();
  void RequestStop();
  // Routes one request; public for tests.
  HttpResponse HandleRequest(const HttpRequest& request);
  OfficeScheduler& scheduler() { return scheduler_; }
  OfficeStore& store() { return store_; }

 private:
  void AcceptLoop();
  void HandleClient(naim::platform::SocketHandle client_fd);
  HttpResponse HandleGet(const std::vector<std::string>& parts, const HttpRequest& request);
  HttpResponse HandlePost(const std::vector<std::string>& parts, const HttpRequest& request);
  nlohmann::json State();
  // The tasks that the caller gives with a goal, checked; an empty list when
  // the body has no tasks.
  nlohmann::json GoalTasks(const nlohmann::json& body);
  // The JSON schema of the goal result, checked; null when the body has none.
  static nlohmann::json GoalResultSchema(const nlohmann::json& body);
  nlohmann::json Rooms(const nlohmann::json& agents, const nlohmann::json& orchestrator) const;
  // The configured limits with the runtime overrides of the office store.
  OfficeConfig::Limits EffectiveLimits();
  // The limits in use and the runtime overrides: {limits, limit_overrides}.
  nlohmann::json LimitsState();
  static std::vector<std::string> SplitPath(const std::string& path);
  static nlohmann::json ParseJsonBody(const HttpRequest& request);
  static int QueryInt(const HttpRequest& request, const std::string& name, int fallback, int min,
                      int max);
  static HttpResponse Json(int status_code, const nlohmann::json& payload);
  // Writes the runtime status file; a ready office adds its summary.
  void WriteRuntimeStatus(const std::string& phase, bool ready);
  void SetReadyFile(bool ready) const;

  OfficeRuntimeConfig config_;
  std::unique_ptr<OfficeModel> model_;
  std::unique_ptr<OfficeReflectionTools> reflection_tools_;
  OfficeStore store_;
  OfficeScheduler scheduler_;
  std::atomic<bool> stop_requested_{false};
  naim::core::ActiveConnectionLimiter connection_limiter_{64};
  naim::platform::SocketHandle listen_fd_ = naim::platform::kInvalidSocket;
};

}  // namespace naim::office
