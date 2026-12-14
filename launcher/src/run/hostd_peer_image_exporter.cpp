#include "run/hostd_peer_image_exporter.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <sstream>
#include <utility>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <sys/wait.h>
#endif

#include "naim/runtime/peer_image_policy.h"

namespace naim::launcher {
namespace {

constexpr std::size_t kMaxListedImages = 512;
constexpr std::size_t kStreamBlockBytes = 1024U * 1024U;

}  // namespace

HostdPeerImageExporter::HostdPeerImageExporter(std::string docker_command)
    : docker_command_(std::move(docker_command)) {}

std::string HostdPeerImageExporter::Capture(const std::string& arguments, bool* ok) const {
  *ok = false;
#if defined(_WIN32)
  (void)arguments;
  return {};
#else
  FILE* pipe = popen((docker_command_ + " " + arguments + " 2>/dev/null").c_str(), "r");
  if (pipe == nullptr) return {};
  std::string output;
  std::array<char, 4096> buffer{};
  std::size_t count = 0;
  while ((count = fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), count);
    if (output.size() > 4U * 1024U * 1024U) break;
  }
  const int status = pclose(pipe);
  *ok = status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
  return output;
#endif
}

std::vector<std::string> HostdPeerImageExporter::ListTransferableImages() const {
  bool ok = false;
  const std::string output =
      Capture("image ls --format '{{.Repository}}:{{.Tag}}'", &ok);
  std::vector<std::string> images;
  if (!ok) return images;
  std::istringstream lines(output);
  for (std::string line; std::getline(lines, line) && images.size() < kMaxListedImages;) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (naim::PeerImagePolicy::IsTransferable(line)) images.push_back(line);
  }
  std::sort(images.begin(), images.end());
  images.erase(std::unique(images.begin(), images.end()), images.end());
  return images;
}

std::optional<std::string> HostdPeerImageExporter::ImageId(const std::string& image) const {
  if (!naim::PeerImagePolicy::IsTransferable(image)) return std::nullopt;
  bool ok = false;
  std::string id = Capture("image inspect --format '{{.Id}}' '" + image + "'", &ok);
  while (!id.empty() && (id.back() == '\n' || id.back() == '\r')) id.pop_back();
  if (!ok || !id.starts_with("sha256:") || id.find_first_of(" \n") != std::string::npos) {
    return std::nullopt;
  }
  return id;
}

bool HostdPeerImageExporter::StreamImage(const int socket_fd, const std::string& image) const {
#if defined(_WIN32)
  (void)socket_fd;
  (void)image;
  return false;
#else
  if (!naim::PeerImagePolicy::IsTransferable(image)) return false;
  FILE* pipe = popen((docker_command_ + " save '" + image + "' 2>/dev/null").c_str(), "r");
  if (pipe == nullptr) return false;
  std::string block(kStreamBlockBytes, '\0');
  bool sent = true;
  std::size_t count = 0;
  while (sent && (count = fread(block.data(), 1, block.size(), pipe)) > 0) {
    std::size_t offset = 0;
    while (offset < count) {
      const ssize_t written = send(socket_fd, block.data() + offset, count - offset, MSG_NOSIGNAL);
      if (written <= 0) {
        sent = false;
        break;
      }
      offset += static_cast<std::size_t>(written);
    }
  }
  // pclose closes the pipe first: after a socket error `docker save` gets
  // EPIPE and stops, so the rest of the image is not read.
  const int status = pclose(pipe);
  return sent && status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

}  // namespace naim::launcher
