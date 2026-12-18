#include "naim/runtime/skills/skills_server.h"

#include <array>
#include <cctype>
#include <chrono>
#include <csignal>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>

#include "naim/http/controller_http_server_support.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_network_manager.h"
#include "naim/security/crypto_utils.h"

namespace naim::skills {

namespace {

constexpr auto kControllerSyncInterval = std::chrono::hours(1);
constexpr auto kControllerSyncStopPollInterval = std::chrono::seconds(1);

std::atomic<bool>* g_stop_requested = nullptr;

void SignalHandler(int) {
  if (g_stop_requested != nullptr) {
    g_stop_requested->store(true);
  }
}

std::string PercentEncodePathSegment(const std::string& value) {
  constexpr char kHex[] = "0123456789ABCDEF";
  std::string encoded;
  encoded.reserve(value.size());
  for (const auto raw : value) {
    const auto ch = static_cast<unsigned char>(raw);
    if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
      encoded.push_back(static_cast<char>(ch));
      continue;
    }
    encoded.push_back('%');
    encoded.push_back(kHex[(ch >> 4) & 0x0F]);
    encoded.push_back(kHex[ch & 0x0F]);
  }
  return encoded;
}

}  // namespace

SkillsServer::SkillsServer(SkillsRuntimeConfig config)
    : config_(std::move(config)), store_(config_.db_path) {}

SkillsServer::~SkillsServer() {
  RequestStop();
}

int SkillsServer::Run() {
  std::filesystem::create_directories(config_.db_path.parent_path());
  std::filesystem::create_directories(config_.status_path.parent_path());

  WriteRuntimeStatus("starting", false);
  SetReadyFile(false);

  g_stop_requested = &stop_requested_;
  std::signal(SIGINT, SignalHandler);
  std::signal(SIGTERM, SignalHandler);

  StartControllerSyncLoop();

  listen_fd_ = naim::controller::ControllerNetworkManager::CreateListenSocket(
      config_.listen_host,
      config_.port);
  WriteRuntimeStatus("running", true);
  SetReadyFile(true);

  try {
    AcceptLoop();
  } catch (...) {
    WriteRuntimeStatus("stopped", false);
    SetReadyFile(false);
    naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(listen_fd_);
    listen_fd_ = naim::platform::kInvalidSocket;
    if (controller_sync_thread_.joinable()) {
      controller_sync_thread_.join();
    }
    throw;
  }

  WriteRuntimeStatus("stopped", false);
  SetReadyFile(false);
  naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(listen_fd_);
  listen_fd_ = naim::platform::kInvalidSocket;
  if (controller_sync_thread_.joinable()) {
    controller_sync_thread_.join();
  }
  return 0;
}

void SkillsServer::RequestStop() {
  const bool was_requested = stop_requested_.exchange(true);
  if (!was_requested && naim::platform::IsSocketValid(listen_fd_)) {
    WriteRuntimeStatus("stopping", false);
    SetReadyFile(false);
    naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(listen_fd_);
  }
  if (controller_sync_thread_.joinable() &&
      controller_sync_thread_.get_id() != std::this_thread::get_id()) {
    controller_sync_thread_.join();
  }
}

void SkillsServer::AcceptLoop() {
  while (!stop_requested_.load()) {
    const auto client_fd = accept(listen_fd_, nullptr, nullptr);
    if (!naim::platform::IsSocketValid(client_fd)) {
      if (stop_requested_.load() || naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      throw std::runtime_error(
          "accept failed: " + naim::controller::ControllerNetworkManager::SocketErrorMessage());
    }
    if (!connection_limiter_.TryAcquire()) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd,
          BuildJsonResponse(
              503,
              nlohmann::json{{"error", "connection_limit_reached"},
                             {"message", "too many concurrent connections"}}));
      naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(
          client_fd);
      continue;
    }
    std::thread([this, client_fd]() {
      naim::core::ActiveConnectionScope connection_scope(&connection_limiter_);
      HandleClient(client_fd);
    }).detach();
  }
}

void SkillsServer::HandleClient(naim::platform::SocketHandle client_fd) {
  const auto read_result = naim::core::ReadBoundedHttpRequest(
      client_fd, naim::core::BoundedHttpReadLimits{},
      [](const std::string &request_data) {
        return naim::controller::ControllerHttpServerSupport::
            ExpectedRequestBytes(request_data);
      });
  if (read_result.status == naim::core::BoundedHttpReadStatus::complete) {
    try {
      const HttpRequest request =
          naim::controller::ControllerHttpServerSupport::ParseHttpRequest(
              read_result.request_data);
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd,
          HandleRequest(request));
    } catch (const ApiError& error) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd,
          BuildJsonResponse(
              error.status(),
              nlohmann::json{{"error", error.code()}, {"message", error.message()}}));
    } catch (const std::exception& error) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd,
          BuildJsonResponse(
              500,
              nlohmann::json{{"error", "internal_error"}, {"message", error.what()}}));
    }
  } else {
    const int status_code =
        naim::core::BoundedHttpReadStatusCode(read_result.status);
    if (status_code != 0) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd,
          BuildJsonResponse(status_code,
                            nlohmann::json{{"error", "invalid_http_request"},
                                           {"message", read_result.message}}));
    }
  }
  naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
}

HttpResponse SkillsServer::HandleRequest(const HttpRequest& request) {
  if (request.method == "GET") {
    return HandleGet(request);
  }
  if (request.method == "POST") {
    return HandlePost(request);
  }
  throw ApiError(405, "method_not_allowed", "method not allowed");
}

HttpResponse SkillsServer::HandleGet(const HttpRequest& request) {
  const auto parts = SplitPath(request.path);
  if (parts.size() == 1 && parts[0] == "health") {
    return BuildJsonResponse(200, nlohmann::json{{"ok", true}, {"ready", true}});
  }
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "skills") {
    return BuildJsonResponse(200, nlohmann::json{{"skills", store_.ListSkills()}});
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "skills") {
    return BuildJsonResponse(200, store_.GetSkill(parts[2]));
  }
  throw ApiError(404, "not_found", "route not found");
}

HttpResponse SkillsServer::HandlePost(const HttpRequest& request) {
  const auto parts = SplitPath(request.path);
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "sync") {
    return BuildJsonResponse(200, SyncFromController());
  }
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "skills" && parts[2] == "resolve") {
    return BuildJsonResponse(200, store_.ResolveSkills(ParseJsonBody(request)));
  }
  throw ApiError(404, "not_found", "route not found");
}

std::vector<std::string> SkillsServer::SplitPath(const std::string& path) const {
  std::vector<std::string> parts;
  std::size_t start = 0;
  while (start < path.size()) {
    while (start < path.size() && path[start] == '/') {
      ++start;
    }
    if (start >= path.size()) {
      break;
    }
    const std::size_t end = path.find('/', start);
    parts.push_back(path.substr(start, end == std::string::npos ? std::string::npos : end - start));
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
  return parts;
}

nlohmann::json SkillsServer::ParseJsonBody(const HttpRequest& request) {
  if (request.body.empty()) {
    return nlohmann::json::object();
  }
  const auto payload = nlohmann::json::parse(request.body, nullptr, false);
  if (payload.is_discarded()) {
    throw ApiError(400, "invalid_json", "invalid JSON body");
  }
  return payload;
}

HttpResponse SkillsServer::BuildJsonResponse(int status_code, const nlohmann::json& payload) const {
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.body = payload.dump();
  return response;
}

void SkillsServer::StartControllerSyncLoop() {
  if (controller_sync_thread_.joinable()) {
    return;
  }
  controller_sync_thread_ = std::thread([this]() {
    while (!stop_requested_.load()) {
      SyncFromController();
      const auto deadline = std::chrono::steady_clock::now() + kControllerSyncInterval;
      while (!stop_requested_.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(kControllerSyncStopPollInterval);
      }
    }
  });
}

std::vector<std::pair<std::string, std::string>> SkillsServer::ControllerSyncHeaders() const {
  std::vector<std::pair<std::string, std::string>> headers = {
      {"Accept", "application/json"},
      {"Cache-Control", "no-store"},
      {"X-Naim-Plane-Runtime-Role", "skills"},
      {"X-Naim-Plane-Runtime-Plane", config_.plane_name},
      {"X-Naim-Plane-Runtime-Instance", config_.instance_name},
      {"X-Naim-Plane-Runtime-Node", config_.node_name},
  };
  if (!config_.plane_runtime_token.empty()) {
    headers.emplace_back("Authorization", "Bearer " + config_.plane_runtime_token);
  }
  return headers;
}

std::optional<std::string> SkillsServer::FetchPackage(
    const naim::controller::ControllerEndpointTarget& target,
    const std::string& sha256) const {
  const std::string path = "/api/v1/planes/" + PercentEncodePathSegment(config_.plane_name) +
                           "/skills/packages/" + PercentEncodePathSegment(sha256);
  const auto response = SendControllerHttpRequest(target, "GET", path, "", ControllerSyncHeaders());
  if (response.status_code != 200) {
    std::cerr << "[naim-skills] package fetch failed: status=" << response.status_code
              << " sha256=" << sha256 << "\n";
    return std::nullopt;
  }
  if (naim::ComputeSha256Hex(response.body) != sha256) {
    std::cerr << "[naim-skills] package fetch failed: sha256 mismatch sha256=" << sha256 << "\n";
    return std::nullopt;
  }
  return response.body;
}

nlohmann::json SkillsServer::SyncFromController() {
  if (config_.controller_url.empty() || config_.plane_name.empty() ||
      config_.plane_name == "unknown") {
    return nlohmann::json{
        {"status", "skipped"},
        {"reason", "controller_url_or_plane_name_missing"},
    };
  }

  try {
    const auto target = ParseControllerEndpointTarget(config_.controller_url);
    const std::string path =
        "/api/v1/planes/" + PercentEncodePathSegment(config_.plane_name) + "/skills";
    const auto response = SendControllerHttpRequest(target, "GET", path, "", ControllerSyncHeaders());
    if (response.status_code != 200) {
      std::cerr << "[naim-skills] controller sync skipped: status="
                << response.status_code << " path=" << path << "\n";
      return nlohmann::json{
          {"status", "skipped"},
          {"reason", "controller_status"},
          {"status_code", response.status_code},
      };
    }

    const auto payload = nlohmann::json::parse(response.body, nullptr, false);
    if (payload.is_discarded() || !payload.is_object() ||
        !payload.contains("skills") || !payload.at("skills").is_array()) {
      std::cerr << "[naim-skills] controller sync skipped: malformed payload\n";
      return nlohmann::json{
          {"status", "skipped"},
          {"reason", "malformed_controller_payload"},
      };
    }

    std::vector<nlohmann::json> items;
    std::map<std::string, std::string> packages;
    // Skills whose packages are not available now keep their replica copy.
    std::set<std::string> keep_ids;
    for (const auto& item : payload.at("skills")) {
      if (!item.is_object() || !item.contains("id") || !item.at("id").is_string() ||
          item.at("id").get_ref<const std::string&>().empty()) {
        continue;
      }
      const std::string skill_id = item.at("id").get<std::string>();
      std::set<std::string> needed;
      const auto add_package = [&needed](const nlohmann::json& version) {
        if (version.is_object() && version.contains("package") &&
            version.at("package").is_object() &&
            version.at("package").contains("sha256") &&
            version.at("package").at("sha256").is_string() &&
            !version.at("package").at("sha256").get_ref<const std::string&>().empty()) {
          needed.insert(version.at("package").at("sha256").get<std::string>());
        }
      };
      add_package(item.value("current", nlohmann::json(nullptr)));
      for (const auto& version : item.value("chain", nlohmann::json::array())) {
        add_package(version);
      }
      bool complete = true;
      for (const auto& sha256 : needed) {
        if (packages.count(sha256) != 0 || store_.HasPackage(sha256)) {
          continue;
        }
        auto blob = FetchPackage(target, sha256);
        if (!blob.has_value()) {
          complete = false;
          break;
        }
        packages.emplace(sha256, std::move(*blob));
      }
      if (!complete) {
        keep_ids.insert(skill_id);
        continue;
      }
      items.push_back(item);
    }

    store_.ReplaceCatalog(items, packages, keep_ids);
    std::cout << "[naim-skills] controller sync skills=" << items.size()
              << " failed=" << keep_ids.size() << "\n";
    return nlohmann::json{
        {"status", keep_ids.empty() ? "ok" : "partial"},
        {"skills", items.size()},
        {"failed_skill_ids", keep_ids},
        {"plane_name", config_.plane_name},
    };
  } catch (const std::exception& error) {
    std::cerr << "[naim-skills] controller sync failed: " << error.what() << "\n";
    return nlohmann::json{
        {"status", "error"},
        {"message", error.what()},
    };
  }
}

void SkillsServer::WriteRuntimeStatus(const std::string& phase, bool ready) const {
  naim::RuntimeStatus status;
  status.plane_name = config_.plane_name;
  status.control_root = config_.control_root;
  status.controller_url = config_.controller_url;
  status.instance_name = config_.instance_name;
  status.instance_role = config_.instance_role;
  status.node_name = config_.node_name;
  status.runtime_backend = "sqlite-http";
  status.runtime_phase = phase;
  status.started_at = SkillsStore::UtcNow();
  status.last_activity_at = status.started_at;
  status.ready = ready;
  status.active_model_ready = true;
  status.gateway_plan_ready = false;
  status.inference_ready = ready;
  status.gateway_ready = false;
  status.launch_ready = ready;
  SaveRuntimeStatusJson(status, config_.status_path.string());
}

void SkillsServer::SetReadyFile(bool ready) const {
  if (ready) {
    std::filesystem::create_directories(config_.ready_path.parent_path());
    std::ofstream output(config_.ready_path);
    output << "ready\n";
    return;
  }
  std::error_code error;
  std::filesystem::remove(config_.ready_path, error);
}

}  // namespace naim::skills
