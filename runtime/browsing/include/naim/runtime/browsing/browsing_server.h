#pragma once

#include "naim/runtime/browsing/process_support.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/core/bounded_http_socket.h"
#include "naim/core/platform_compat.h"

namespace naim::browsing {

class CefBrowserBackend;

struct BrowsingPolicy {
  bool cef_enabled = true;
  bool browser_session_enabled = false;
  bool rendered_browser_enabled = true;
  bool login_enabled = false;
  std::vector<std::string> allowed_domains;
  std::vector<std::string> blocked_domains;
  std::vector<std::string> blocked_targets;
  bool response_review_enabled = true;
  std::string policy_version = "webgateway-v1";
  int max_search_results = 8;
  int max_fetch_bytes = 262144;
  int max_browser_sessions = 16;
  int browser_session_idle_timeout_seconds = 900;
};

struct SearchResult {
  std::string url;
  std::string domain;
  std::string title;
  std::string snippet;
  std::optional<std::string> published_at;
  std::string backend = "broker_search";
  bool rendered = false;
  double score = 0.0;
};

struct FetchResult {
  std::string url;
  std::string final_url;
  std::string content_type;
  std::string fetched_at;
  std::string backend = "broker_fetch";
  bool rendered = false;
  std::optional<std::string> title;
  std::optional<std::string> screenshot_path;
  std::string visible_text;
  // Complete normalized static view. visible_text is only the policy preview.
  nlohmann::json source_document = nullptr;
  std::string response_hash;
  nlohmann::json citations = nlohmann::json::array();
  std::vector<std::string> injection_flags;
};

struct BrowsingRuntimeConfig {
  std::string plane_name = "unknown";
  std::string instance_name = "webgateway-unknown";
  std::string instance_role = "webgateway";
  std::string node_name = "unknown";
  std::string control_root;
  std::string controller_url = "http://controller.internal:18080";
  // Empty only for isolated legacy parser fixtures. Run requires the managed URL.
  std::string egress_url;
  std::filesystem::path status_path = "/naim/private/webgateway-runtime-status.json";
  std::filesystem::path state_root = "/naim/private/sessions";
  std::filesystem::path ready_path = "/tmp/naim-ready";
  std::filesystem::path search_helper_path = "/runtime/browsing/tools/search_ddgs.py";
  std::size_t audit_log_max_bytes = 32U * 1024U * 1024U;
  std::size_t audit_log_archive_count = 8;
  int audit_log_compression_level = 9;
  std::string listen_host = "0.0.0.0";
  int port = 18130;
  BrowsingPolicy policy;
};

class BrowsingServer final {
 public:
  explicit BrowsingServer(BrowsingRuntimeConfig config);
  ~BrowsingServer();

  BrowsingServer(const BrowsingServer&) = delete;
  BrowsingServer& operator=(const BrowsingServer&) = delete;

  int Run();
  void RequestStop();

  static BrowsingPolicy ParsePolicyJson(const std::string& json_text);
  static bool IsSafeBrowsingUrl(
      const std::string& url,
      const BrowsingPolicy& policy,
      std::string* reason = nullptr,
      std::string* normalized_host = nullptr);
  static std::vector<SearchResult> ParseBingRssResults(
      const std::string& rss_xml,
      const std::string& query,
      const BrowsingPolicy& policy,
      const std::vector<std::string>& requested_domains,
      int limit);
  static std::vector<SearchResult> ParseBingHtmlResults(
      const std::string& html,
      const std::string& query,
      const BrowsingPolicy& policy,
      const std::vector<std::string>& requested_domains,
      int limit);
  static std::vector<SearchResult> ParseBraveHtmlResults(
      const std::string& html,
      const std::string& query,
      const BrowsingPolicy& policy,
      const std::vector<std::string>& requested_domains,
      int limit);
  static std::vector<SearchResult> ParseGoogleHtmlResults(
      const std::string &html, const std::string &query,
      const BrowsingPolicy &policy,
      const std::vector<std::string> &requested_domains, int limit,
      const std::function<std::string(const std::string &)> &resolve_redirect =
          {});
  static std::vector<SearchResult> ParseYahooHtmlResults(
      const std::string& html,
      const std::string& query,
      const BrowsingPolicy& policy,
      const std::vector<std::string>& requested_domains,
      int limit);
  static FetchResult SanitizeFetchedDocument(
      const std::string& requested_url,
      const std::string& final_url,
      const std::string& content_type,
      const std::string& body,
      const BrowsingPolicy& policy);
  static std::vector<std::string> DetectInjectionFlags(const std::string& text);
  static nlohmann::json BuildWebGatewayDisabledContext();

 private:
  struct SessionRecord {
    std::string id;
    std::string current_url;
    std::filesystem::path root;
    std::string created_at;
    std::string updated_at;
    std::set<std::string> visited_domains;
    std::chrono::steady_clock::time_point last_accessed_at =
        std::chrono::steady_clock::now();
  };

  void AcceptLoop();
  void HandleClient(naim::platform::SocketHandle client_fd);
  HttpResponse HandleRequest(const HttpRequest& request);
  HttpResponse HandleGet(const HttpRequest& request);
  HttpResponse HandlePost(const HttpRequest& request);
  HttpResponse HandleDelete(const HttpRequest& request);
  std::vector<std::string> SplitPath(const std::string& path) const;
  static nlohmann::json ParseJsonBody(const HttpRequest& request);
  HttpResponse BuildJsonResponse(int status_code, const nlohmann::json& payload) const;
  void WriteRuntimeStatus(const std::string& phase, bool ready) const;
  void SetReadyFile(bool ready) const;
  std::string UtcNow() const;
  void AppendAuditLog(const nlohmann::json& payload) const;

  nlohmann::json BuildStatusPayload() const;
  nlohmann::json HandleSearchPayload(const nlohmann::json& payload);
  nlohmann::json HandleFetchPayload(const nlohmann::json& payload);
  nlohmann::json ExecuteReleasedOperation(const nlohmann::json& payload,
                                        const nlohmann::json& operation) const;
  nlohmann::json SearchThroughBoundary(const nlohmann::json& payload);
  nlohmann::json HandleWebGatewayResolvePayload(const nlohmann::json& payload);
  nlohmann::json HandleWebGatewayReviewPayload(const nlohmann::json& payload);
  nlohmann::json CreateSession(const nlohmann::json& payload);
  nlohmann::json ReadSession(const std::string &session_id);
  nlohmann::json ApplySessionAction(const std::string& session_id, const nlohmann::json& payload);
  nlohmann::json DeleteSession(const std::string& session_id);
  void CleanupExpiredSessions();
  void SessionCleanupLoop();
  void StopSessionCleanup();
  void ReleaseSessionResources(const SessionRecord &session);

  std::string NewSessionId() const;
  std::optional<FetchResult> FetchUrlViaBroker(
      const std::string& url,
      std::string* error_code,
      std::string* error_message) const;
  std::optional<FetchResult> FetchUrl(
      const std::string& url,
      std::string* error_code,
      std::string* error_message,
      bool force_rendered = false) const;

  BrowsingRuntimeConfig config_;
  std::atomic<bool> stop_requested_{false};
  std::atomic<int> stop_signal_{0};
  naim::core::ActiveConnectionLimiter connection_limiter_{64};
  std::string started_at_;
  naim::platform::SocketHandle listen_fd_ = naim::platform::kInvalidSocket;
  std::unique_ptr<CefBrowserBackend> cef_backend_;
  mutable std::mutex sessions_mutex_;
  mutable std::mutex audit_log_mutex_;
  struct SearchProviderState {
    std::chrono::steady_clock::time_point retry_at{};
    std::string outcome = "unverified";
    int http_status = 0;
    std::string browser_outcome = "unverified";
    std::string browser_error;
  };
  struct SearchCacheEntry {
    std::chrono::steady_clock::time_point expires_at;
    nlohmann::json response;
    std::size_t bytes;
  };
  std::function<CommandResult(const CommandRequest &)> search_transport_ =
      RunCommandCapture;
  std::function<CommandResult(const CommandRequest &)> outbound_transport_ =
      RunCommandCapture;
  mutable std::mutex search_mutex_;
  std::map<std::string, SearchProviderState> search_providers_;
  std::map<std::string, SearchCacheEntry> search_cache_;
  std::size_t search_cache_bytes_ = 0;
  std::chrono::steady_clock::time_point search_verified_at_{};
  std::string search_outcome_ = "unverified";
  std::unordered_map<std::string, SessionRecord> sessions_;
  std::mutex session_cleanup_mutex_;
  std::condition_variable session_cleanup_cv_;
  std::thread session_cleanup_thread_;
};

}  // namespace naim::browsing
