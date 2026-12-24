#pragma once

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/host/app/hostd_command_support.h"
#include "naim/host/backend/hostd_backend.h"

namespace naim::hostd {

// Loads a NAIM release image from a peer host over the LAN. A host that gets
// a new image announces it to its peers (HostdPeerService); the peer
// discovery state of this host lists the announced images. The controller
// issues a ticket for one image of one source, and the source streams
// `docker save` into `docker load` here.
class HostdPeerImageSupport final {
 public:
  // The controller session and the peer discovery state of this host.
  struct Source {
    HostdBackend* backend = nullptr;
    std::string node_name;
    std::filesystem::path state_root;
  };

  static constexpr std::chrono::seconds kRetryInterval{10};

  explicit HostdPeerImageSupport(const HostdCommandSupport& command_support);

  // Tries the peers that announced the image. With a wait, tries again until
  // a peer announces it or the wait ends. True when the image is here.
  bool LoadFromPeers(
      const std::string& image,
      const Source& source,
      std::chrono::seconds wait) const;
  // Returns false for a missing image. Throws for an invalid pin map or
  // a local image that does not match all configured pins.
  bool LocalImageAvailable(const std::string& image) const;

  struct Candidate {
    std::string name;
    std::string endpoint;
    bool operator==(const Candidate&) const = default;
  };

  // The peers that announced the image and are reachable, nearest first.
  static std::vector<Candidate> PeersWithImage(
      const nlohmann::json& peer_state, const std::string& image);

 private:
  struct ImagePins {
    std::string layers;
    std::string runtime;

    bool Matches(const ImagePins& actual) const {
      return (layers.empty() || layers == actual.layers) &&
             (runtime.empty() || runtime == actual.runtime);
    }
  };

  static ImagePins ExpectedPins(const std::string& image);
  std::optional<ImagePins> Inspect(const std::string& image, bool runtime) const;
  bool LoadFromPeer(
      const std::string& image,
      const Source& source,
      const Candidate& peer,
      const ImagePins& pins) const;
  // Streams the download into `docker load` through HostdImageArchiveFilter.
  // Empty on success, else the reason of the failure.
  std::string StreamIntoDockerLoad(const std::string& curl_command, const std::string& image) const;
  nlohmann::json ReadPeerState(const std::filesystem::path& state_root) const;

  const HostdCommandSupport& command_support_;
};

}  // namespace naim::hostd
