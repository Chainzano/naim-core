#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "naim/core/bounded_http_socket.h"
#include "naim/host/config/node_config_loader.h"
#include "naim/host/peer/hostd_peer_image_catalog.h"
#include "naim/host/peer/hostd_peer_image_exporter.h"

namespace naim::hostd {

class HostdBackend;

class HostdPeerService final {
 public:
  explicit HostdPeerService(NaimNodeConfig options);
  ~HostdPeerService() noexcept;

  HostdPeerService(const HostdPeerService&) = delete;
  HostdPeerService& operator=(const HostdPeerService&) = delete;

  bool enabled() const { return enabled_; }
  void Start();
  void Stop();
#if defined(NAIM_HOSTD_PEER_SERVICE_TESTING)
  // A peer with an endpoint counts as reachable over TCP.
  void RecordPeerForTesting(const std::string& peer_node_name,
                            const std::string& remote_address = {},
                            const std::string& peer_endpoint = {},
                            const std::string& instance_id = {});
  const std::string& InstanceIdForTesting() const { return instance_id_; }
  void AuthorizeImageForTesting(const std::string& ticket_id, const std::string& image);
  void ScanLocalImagesForTesting();
  void SetBackendForTesting(std::unique_ptr<HostdBackend> backend);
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
    // Random per peer service start: a new value means the peer restarted.
    std::string instance_id;
    // Local to this discovery record. Never reuse it after eviction.
    std::uint64_t generation = 0;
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
    std::chrono::steady_clock::time_point refresh_at = std::chrono::steady_clock::time_point::max();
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
    std::chrono::steady_clock::time_point refresh_at = std::chrono::steady_clock::time_point::max();
  };

  void BeaconLoop();
  void ListenLoop();
  // Joins the discovery group on each LAN address that has no membership
  // yet. Hostd can start before the network (at boot): the next call, some
  // seconds later, joins then.
  void JoinDiscoveryGroup(int fd, std::set<std::string>* joined) const;
  // Lists the local release images; announces a changed set to the peers.
  void ImageLoop();
  void AnnounceLocalImages();
  bool PostPeerJson(const std::string& endpoint, const std::string& path,
                    const std::string& body) const;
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

  void HandleHttpClient(int client_fd);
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

  std::string HandleImageAnnounce(
      int client_fd,
      const std::string& body,
      int* status_code);
  // Streams the image when the ticket allows it and returns true. Otherwise
  // it sets the error response and returns false.
  bool ServeImageExport(
      int client_fd,
      const std::string& body,
      int* status_code,
      std::string* response_body) const;
  std::string HandlePeerBatchRequest(const HttpPeerRequest &request,
                                     int *status_code,
                                     std::string *content_type) const;
  std::string HandlePeerBatchDownload(const std::string &body, int *status_code,
                                      std::string *content_type) const;

  // The entries of a valid transfer ticket: from the cache, or after a
  // check by the controller.
  std::optional<std::vector<std::string>> ValidTicketEntries(
      const std::string& ticket_id,
      std::uintmax_t* max_chunk_bytes) const;
  bool ValidateTicketForImage(const std::string& ticket_id, const std::string& image) const;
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
                            std::string *reuse_manifests = nullptr,
                            bool refresh = false) const;
  std::filesystem::path ResolveUploadTargetPath(const std::string& relative_path) const;
  std::string ReadPrivateKey() const;

  NaimNodeConfig options_;
  bool enabled_ = true;
  int peer_port_ = 29999;
  int discovery_port_ = 29998;
  std::string discovery_group_ = "239.255.42.42";
  std::string bind_address_ = "0.0.0.0";
  std::string advertised_address_;
  std::string discovery_mode_ = "udp-multicast";
  std::vector<std::string> discovery_peers_;
  std::string peer_cluster_id_;
  std::string instance_id_;
  std::size_t max_discovered_peers_ = 1024;
  std::chrono::seconds peer_idle_ttl_{300};
  std::size_t max_transfer_tickets_ = 256;
  naim::core::ActiveConnectionLimiter connection_limiter_;
  std::atomic<bool> stop_requested_{false};
  std::thread beacon_thread_;
  std::thread listen_thread_;
  std::thread http_thread_;
  std::thread image_thread_;
  HostdPeerImageExporter image_exporter_;
  // `docker save` streams are long: they use their own small limit, so they
  // do not take all peer connections from file transfers.
  mutable naim::core::ActiveConnectionLimiter image_export_limiter_{2};
  HostdPeerImageCatalog image_catalog_;
  mutable std::mutex active_connections_mutex_;
  mutable std::condition_variable active_connections_cv_;
  mutable std::mutex peers_mutex_;
  std::map<std::string, PeerRecord> peers_;
  std::uint64_t next_peer_generation_ = 0;
  bool peer_state_dirty_ = false;
  std::chrono::steady_clock::time_point last_peer_state_write_{};
  mutable std::mutex backend_mutex_;
  mutable std::time_t next_ticket_prune_ = 0;
  mutable std::mutex ticket_mutex_;
  mutable std::unique_ptr<HostdBackend> cached_backend_;
  mutable std::map<std::string, CachedTransferTicket> transfer_ticket_cache_;
  mutable std::map<std::string, CachedUploadTicket> upload_ticket_cache_;
};

}  // namespace naim::hostd
