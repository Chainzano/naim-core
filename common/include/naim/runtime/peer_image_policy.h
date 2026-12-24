#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace naim {

// Hosts send NAIM release images to each other over the LAN (peer image
// transfer). Accept only chainzano.com/naim/ and localhost:5000/naim/
// with an immutable tag. The tag starts with 7 to 64 lowercase hexadecimal
// characters (the release commit), optionally followed by "-<suffix>", for
// example "localhost:5000/naim/hostd:<commit>-vulkan-amd64". A digest
// reference cannot go this way, because `docker load` does not keep digests.
// The accepted characters are also safe in a single-quoted shell word.
class PeerImagePolicy final {
 public:
  static bool IsTransferable(std::string_view image);
  // Accepts the IPv4 HTTP origin that Hostd advertises for image transfers.
  static bool IsDirectEndpoint(std::string_view endpoint);

  // The entry of a transfer ticket that allows the transfer of one image. It
  // is not an absolute path, so it never matches a file path of a file ticket.
  static std::string TicketEntry(std::string_view image);

  // The signed transfer appends a Base64 Ed25519 signature to the archive.
  static constexpr std::size_t kTransferSignatureBytes = 88;
  static std::string TransferProof(std::string_view ticket_id, std::string_view image,
                                   std::string_view content_id, std::string_view archive_hash);

  // `docker image inspect --format` of the image content: platform and
  // layer digests from the image config. Image ids differ between the
  // overlay2 and the containerd image stores; this text does not.
  static constexpr std::string_view kContentInspectFormat =
      "{{.Os}}/{{.Architecture}} {{json .RootFS.Layers}}";
  // "sha256:<hex>" of the trimmed inspect output, or empty for empty output.
  static std::string ContentId(std::string_view inspect_output);

  // Version 1 covers the layer pin and selected Docker startup settings.
  // Empty on malformed inspection data. Never log the supplied configuration.
  static std::string RuntimeId(std::string_view layer_pin, std::string_view config_json);

 private:
  static bool IsRepositoryComponent(std::string_view component);
  static bool IsImmutableTag(std::string_view tag);
};

}  // namespace naim
