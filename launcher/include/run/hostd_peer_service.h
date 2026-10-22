#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "config/launcher_options.h"
#include "naim/core/bounded_http_socket.h"

namespace naim::hostd {
class HttpHostdBackend;
}

namespace naim::launcher {

class HostdPeerService final {
 public:
  explicit HostdPeerService(HostdRunOptions options);
  ~HostdPeerService() noexcept;

  HostdPeerService(const HostdPeerService&) = delete;
  HostdPeerService& operator=(const HostdPeerService&) = delete;

  bool enabled() const { return enabled_; }
  void Start();
  void Stop();
#if defined(NAIM_HOSTD_PEER_SERVICE_TESTING)
  void RecordPeerForTesting(const std::string& peer_node_name);
  void FlushPeerStateForTesting();
  void AuthorizeDownloadForTesting(const std::string &ticket_id,
                                   const std::vector<std::string> &paths);
  void AuthorizeUploadForTesting(const std::string &ticket_id,
                                 const std::string &relative_path,
                                 const std::string &sha256, std::uintmax_t size,
                                 const std::string &purpose = "file");
#endif

 private:
  struct PeerRecord {
    std::string peer_node_name;
    std::string peer_endpoint;
    std::string cluster_id;
    std::string controller_url;
    std::string controller_fingerprint;
    std::string local_interface;
    std::string remote_address;
    bool seen_udp = false;
    bool tcp_reachable = false;
    int rtt_ms = 0;
    std::string last_seen_at;
    std::string last_probe_at;
    std::chrono::steady_clock::time_point last_seen_monotonic;
  };
  struct HttpPeerRequest {
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers;
    std::string body;
  };
  struct CachedTransferTicket {
    std::vector<std::string> source_paths;
    std::uintmax_t max_chunk_bytes = 0;
    std::time_t expires_at_epoch = 0;
  };
  struct CachedUploadTicket {
    std::string purpose = "file";
    std::string reuse_manifests = "[]";
    std::string relative_path;
    std::string sha256;
    std::uintmax_t size_bytes = 0;
    std::uintmax_t max_chunk_bytes = 0;
    bool if_missing = true;
    std::time_t expires_at_epoch = 0;
  };

  void BeaconLoop();
  void ListenLoop();
  void HttpLoop();
  void RecordPeer(PeerRecord peer);
  void WritePeerState(bool force = false);
  void PrunePeersLocked(std::chrono::steady_clock::time_point now);
  void PruneTransferTicketsLocked(std::time_t now) const;
  bool ProbePeerHealth(const std::string& endpoint, int* rtt_ms) const;
  std::string BuildBeaconPayload() const;
  std::string PeerClusterId() const;
  bool BeaconMatchesCluster(const nlohmann::json& payload) const;
  std::string BuildAdvertisedEndpoint() const;
  std::string BestLanAddress() const;
  std::vector<std::pair<std::string, std::string>> LocalInterfaceAddresses() const;
  std::string CurrentTimestamp() const;

  void HandleHttpClient(int client_fd) const;
  HttpPeerRequest ParseHttpPeerRequest(const std::string& request) const;
  std::string HandlePeerJsonRequest(
      const std::string& path,
      const std::string& body,
      int* status_code,
      std::string* content_type) const;
  std::string HandlePeerChunkRequest(
      const std::string& body,
      int* status_code,
      std::string* content_type) const;
  std::string HandlePeerUploadStartRequest(
      const std::string& body,
      int* status_code,
      std::string* content_type) const;
  std::string HandlePeerUploadChunkRequest(
      const HttpPeerRequest& request,
      int* status_code,
      std::string* content_type) const;
  std::string HandlePeerUploadCompleteRequest(
      const std::string& body,
      int* status_code,
      std::string* content_type) const;

  std::string HandlePeerBatchRequest(const HttpPeerRequest &request,
                                     int *status_code,
                                     std::string *content_type) const;
  std::string HandlePeerBatchDownload(const std::string &body, int *status_code,
                                      std::string *content_type) const;

  bool ValidateTicketForPath(
      const std::string& ticket_id,
      const std::string& source_path,
      std::vector<std::string>* allowed_paths,
      std::uintmax_t* max_chunk_bytes) const;
  bool IsPathAllowed(
      const std::string& source_path,
      const std::vector<std::string>& allowed_paths) const;
  bool IsPathUnderStorageRoot(const std::string& source_path) const;
  bool ValidateUploadTicket(const std::string &ticket_id,
                            std::string *target_relative_path,
                            std::string *sha256, std::uintmax_t *size_bytes,
                            bool *if_missing, std::uintmax_t *max_chunk_bytes,
                            std::string *purpose = nullptr,
                            std::string *reuse_manifests = nullptr) const;
  std::filesystem::path ResolveUploadTargetPath(const std::string& relative_path) const;
  std::string ReadPrivateKey() const;

  HostdRunOptions options_;
  bool enabled_ = true;
  int peer_port_ = 29999;
  int discovery_port_ = 29998;
  std::string discovery_group_ = "239.255.42.42";
  std::string bind_address_ = "0.0.0.0";
  std::string advertised_address_;
  std::string discovery_mode_ = "udp-multicast";
  std::vector<std::string> discovery_peers_;
  std::string peer_cluster_id_;
  std::size_t max_discovered_peers_ = 1024;
  std::chrono::seconds peer_idle_ttl_{300};
  std::size_t max_transfer_tickets_ = 256;
  naim::core::ActiveConnectionLimiter connection_limiter_;
  std::atomic<bool> stop_requested_{false};
  std::thread beacon_thread_;
  std::thread listen_thread_;
  std::thread http_thread_;
  mutable std::mutex active_connections_mutex_;
  mutable std::condition_variable active_connections_cv_;
  mutable std::mutex peers_mutex_;
  std::map<std::string, PeerRecord> peers_;
  bool peer_state_dirty_ = false;
  std::chrono::steady_clock::time_point last_peer_state_write_{};
  mutable std::mutex backend_mutex_;
  mutable std::time_t next_ticket_prune_ = 0;
  mutable std::unique_ptr<naim::hostd::HttpHostdBackend> cached_backend_;
  mutable std::map<std::string, CachedTransferTicket> transfer_ticket_cache_;
  mutable std::map<std::string, CachedUploadTicket> upload_ticket_cache_;
};

}  // namespace naim::launcher
