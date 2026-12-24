#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace naim::hostd {

// Which host has which NAIM release image. The local set has a version: a
// change of the set is an update that the peers must hear about. Each peer
// gets the current set once, and again after kReannounceInterval, so a peer
// that lost its catalog (a restart) gets it back.
class HostdPeerImageCatalog final {
 public:
  static constexpr std::chrono::minutes kReannounceInterval{5};
  static constexpr std::size_t kMaxImagesPerHost = 512;
  // A peer that refused the set, or has no image support (an older Hostd),
  // gets the next try after this time.
  static constexpr std::chrono::minutes kRetryAfterFailure{1};

  // Returns true when the local set changed.
  bool SetLocalImages(std::vector<std::string> images);
  // The local set and its version (0 before the first set).
  std::vector<std::string> LocalImages(std::uint64_t* version = nullptr) const;
  // True when the peer must get the local set now.
  bool NeedsAnnouncement(
      const std::string& peer_node_name,
      std::chrono::steady_clock::time_point now) const;
  void MarkAnnounced(
      const std::string& peer_node_name,
      std::uint64_t version,
      std::chrono::steady_clock::time_point now);
  void MarkFailed(
      const std::string& peer_node_name,
      std::chrono::steady_clock::time_point now);
  // Replaces the images that the peer announced (transferable images only).
  std::size_t SetPeerImages(const std::string& peer_node_name, std::vector<std::string> images);
  std::vector<std::string> PeerImages(const std::string& peer_node_name) const;
  // Forgets the peer: it is gone, or it restarted and lost its catalog.
  void ForgetPeer(const std::string& peer_node_name);

 private:
  struct Announcement {
    std::uint64_t version = 0;
    std::chrono::steady_clock::time_point sent_at;
  };

  mutable std::mutex mutex_;
  std::vector<std::string> local_images_;
  std::uint64_t local_version_ = 0;
  std::map<std::string, Announcement> announced_;
  std::map<std::string, std::chrono::steady_clock::time_point> retry_after_;
  std::map<std::string, std::vector<std::string>> peer_images_;
};

}  // namespace naim::hostd
