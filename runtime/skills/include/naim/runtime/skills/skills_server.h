#pragma once

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <thread>

#include "naim/core/bounded_http_socket.h"
#include "naim/core/platform_compat.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/runtime/runtime_status.h"
#include "naim/runtime/skills/skills_store.h"

namespace naim::skills {

struct SkillsRuntimeConfig {
  std::string plane_name = "unknown";
  std::string instance_name = "skills-unknown";
  std::string instance_role = "skills";
  std::string node_name = "unknown";
  std::string control_root;
  std::string controller_url = "http://controller.internal:18080";
  // The plane runtime token (NAIM_PLANE_RUNTIME_TOKEN). The controller trusts
  // the catalog and package sync of this replica only with it.
  std::string plane_runtime_token;
  std::filesystem::path db_path = "/naim/private/skills.sqlite";
  std::filesystem::path status_path = "/naim/private/skills-runtime-status.json";
  std::filesystem::path ready_path = "/tmp/naim-ready";
  std::string listen_host = "0.0.0.0";
  int port = 18120;
};

class SkillsServer final {
 public:
  explicit SkillsServer(SkillsRuntimeConfig config);
  ~SkillsServer();

  SkillsServer(const SkillsServer&) = delete;
  SkillsServer& operator=(const SkillsServer&) = delete;

  int Run();
  void RequestStop();

 private:
  void AcceptLoop();
  void HandleClient(naim::platform::SocketHandle client_fd);
  HttpResponse HandleRequest(const HttpRequest& request);
  HttpResponse HandleGet(const HttpRequest& request);
  HttpResponse HandlePost(const HttpRequest& request);
  std::vector<std::string> SplitPath(const std::string& path) const;
  static nlohmann::json ParseJsonBody(const HttpRequest& request);
  HttpResponse BuildJsonResponse(int status_code, const nlohmann::json& payload) const;
  void StartControllerSyncLoop();
  std::vector<std::pair<std::string, std::string>> ControllerSyncHeaders() const;
  // A package blob of the plane skills; the sha256 of the bytes is checked.
  std::optional<std::string> FetchPackage(const naim::controller::ControllerEndpointTarget& target,
                                          const std::string& sha256) const;
  // Replaces the replica with the plane skill catalog of the controller and
  // fetches the missing package blobs.
  nlohmann::json SyncFromController();
  void WriteRuntimeStatus(const std::string& phase, bool ready) const;
  void SetReadyFile(bool ready) const;

  SkillsRuntimeConfig config_;
  SkillsStore store_;
  std::atomic<bool> stop_requested_{false};
  naim::core::ActiveConnectionLimiter connection_limiter_{64};
  std::thread controller_sync_thread_;
  naim::platform::SocketHandle listen_fd_ = naim::platform::kInvalidSocket;
};

}  // namespace naim::skills
