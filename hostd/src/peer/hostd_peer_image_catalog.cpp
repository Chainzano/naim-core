#include "naim/host/peer/hostd_peer_image_catalog.h"

#include <algorithm>
#include <utility>

#include "naim/runtime/peer_image_policy.h"

namespace naim::hostd {

bool HostdPeerImageCatalog::SetLocalImages(std::vector<std::string> images) {
  std::lock_guard lock(mutex_);
  if (images == local_images_) return false;
  local_images_ = std::move(images);
  ++local_version_;
  return true;
}

std::vector<std::string> HostdPeerImageCatalog::LocalImages(std::uint64_t* version) const {
  std::lock_guard lock(mutex_);
  if (version != nullptr) *version = local_version_;
  return local_images_;
}

bool HostdPeerImageCatalog::NeedsAnnouncement(
    const std::string& peer_node_name,
    const std::chrono::steady_clock::time_point now) const {
  std::lock_guard lock(mutex_);
  if (local_version_ == 0) return false;
  const auto retry = retry_after_.find(peer_node_name);
  if (retry != retry_after_.end() && now < retry->second) return false;
  const auto sent = announced_.find(peer_node_name);
  return sent == announced_.end() || sent->second.version != local_version_ ||
         now - sent->second.sent_at >= kReannounceInterval;
}

void HostdPeerImageCatalog::MarkAnnounced(
    const std::string& peer_node_name,
    const std::uint64_t version,
    const std::chrono::steady_clock::time_point now) {
  std::lock_guard lock(mutex_);
  announced_[peer_node_name] = Announcement{version, now};
  retry_after_.erase(peer_node_name);
}

void HostdPeerImageCatalog::MarkFailed(
    const std::string& peer_node_name,
    const std::chrono::steady_clock::time_point now) {
  std::lock_guard lock(mutex_);
  retry_after_[peer_node_name] = now + kRetryAfterFailure;
}

std::size_t HostdPeerImageCatalog::SetPeerImages(
    const std::string& peer_node_name, std::vector<std::string> images) {
  std::erase_if(images, [](const std::string& image) {
    return !naim::PeerImagePolicy::IsTransferable(image);
  });
  std::sort(images.begin(), images.end());
  images.erase(std::unique(images.begin(), images.end()), images.end());
  if (images.size() > kMaxImagesPerHost) images.resize(kMaxImagesPerHost);
  std::lock_guard lock(mutex_);
  const auto count = images.size();
  peer_images_[peer_node_name] = std::move(images);
  return count;
}

std::vector<std::string> HostdPeerImageCatalog::PeerImages(
    const std::string& peer_node_name) const {
  std::lock_guard lock(mutex_);
  const auto found = peer_images_.find(peer_node_name);
  return found == peer_images_.end() ? std::vector<std::string>{} : found->second;
}

void HostdPeerImageCatalog::ForgetPeer(const std::string& peer_node_name) {
  std::lock_guard lock(mutex_);
  announced_.erase(peer_node_name);
  retry_after_.erase(peer_node_name);
  peer_images_.erase(peer_node_name);
}

}  // namespace naim::hostd
