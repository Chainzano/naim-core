#pragma once

#include <atomic>
#include <optional>
#include <string>
#include <vector>

namespace naim::hostd {

// The Docker side of peer image transfer on the source host: it lists the
// NAIM release images of this host and writes one image as a `docker save`
// stream. Only images that PeerImagePolicy accepts are listed or sent.
class HostdPeerImageExporter final {
 public:
  explicit HostdPeerImageExporter(std::string docker_command);

  // The transferable images of this host, sorted. Nothing when Docker fails,
  // so that a Docker failure is not announced as a host without images.
  std::optional<std::vector<std::string>> ListTransferableImages() const;
  // The content id (PeerImagePolicy::ContentId), or nothing when this host
  // has no such image.
  std::optional<std::string> ContentId(const std::string& image) const;
  // Writes the `docker save` stream of the image to the socket. Returns false
  // when Docker or the socket stops before the end of the stream, or when
  // `stop` becomes true (Hostd stops).
  bool StreamImage(int socket_fd, const std::string& image, const std::atomic<bool>& stop,
                   const std::string& ticket_id = {}, const std::string& content_id = {},
                   const std::string& signing_key = {}) const;

 private:
  std::string Capture(const std::string& arguments, bool* ok) const;

  std::string docker_command_;
};

}  // namespace naim::hostd
