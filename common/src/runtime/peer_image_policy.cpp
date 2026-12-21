#include "naim/runtime/peer_image_policy.h"

#include <cstddef>

#include "naim/security/crypto_utils.h"

namespace naim {
namespace {

constexpr std::string_view kLocalNamespace = "localhost:5000/naim/";
constexpr std::string_view kReleaseNamespace = "chainzano.com/naim/";
constexpr std::size_t kMaxImageReferenceBytes = 256;
constexpr std::size_t kMaxTagBytes = 128;

constexpr bool IsLowerAlnum(const char ch) {
  return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
}

constexpr bool IsHex(const char ch) {
  return (ch >= 'a' && ch <= 'f') || (ch >= '0' && ch <= '9');
}

}  // namespace

bool PeerImagePolicy::IsTransferable(const std::string_view image) {
  if (image.size() > kMaxImageReferenceBytes) return false;
  const auto prefix = image.starts_with(kReleaseNamespace) ? kReleaseNamespace : kLocalNamespace;
  if (!image.starts_with(prefix)) return false;
  const std::string_view rest = image.substr(prefix.size());
  const std::size_t colon = rest.rfind(':');
  if (colon == std::string_view::npos || !IsImmutableTag(rest.substr(colon + 1))) {
    return false;
  }
  std::string_view repository = rest.substr(0, colon);
  while (true) {
    const std::size_t slash = repository.find('/');
    if (!IsRepositoryComponent(repository.substr(0, slash))) return false;
    if (slash == std::string_view::npos) return true;
    repository.remove_prefix(slash + 1);
  }
}

std::string PeerImagePolicy::TicketEntry(const std::string_view image) {
  return "naim-image:" + std::string(image);
}

std::string PeerImagePolicy::ContentId(std::string_view inspect_output) {
  while (!inspect_output.empty() &&
         (inspect_output.back() == '\n' || inspect_output.back() == '\r' ||
          inspect_output.back() == ' ')) {
    inspect_output.remove_suffix(1);
  }
  if (inspect_output.empty()) return {};
  return "sha256:" + naim::ComputeSha256Hex(std::string(inspect_output));
}

// One repository path component: [a-z0-9]+ joined by single . _ or -.
bool PeerImagePolicy::IsRepositoryComponent(const std::string_view component) {
  if (component.empty() || !IsLowerAlnum(component.front()) ||
      !IsLowerAlnum(component.back())) {
    return false;
  }
  for (std::size_t index = 0; index < component.size(); ++index) {
    const char ch = component[index];
    if (IsLowerAlnum(ch)) continue;
    if ((ch != '.' && ch != '_' && ch != '-') || !IsLowerAlnum(component[index + 1])) {
      return false;
    }
  }
  return true;
}

bool PeerImagePolicy::IsImmutableTag(const std::string_view tag) {
  std::size_t hex = 0;
  while (hex < tag.size() && IsHex(tag[hex])) ++hex;
  if (hex < 7 || hex > 64) return false;
  if (hex == tag.size()) return true;
  if (tag[hex] != '-' || hex + 1 == tag.size() || tag.size() > kMaxTagBytes) return false;
  for (std::size_t index = hex + 1; index < tag.size(); ++index) {
    const char ch = tag[index];
    if (!IsLowerAlnum(ch) && ch != '.' && ch != '_' && ch != '-') return false;
  }
  return true;
}

}  // namespace naim
