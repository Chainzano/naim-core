#include "naim/runtime/peer_image_policy.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/core/platform_compat.h"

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

bool PeerImagePolicy::IsDirectEndpoint(std::string_view endpoint) {
  constexpr std::string_view scheme = "http://";
  if (!endpoint.starts_with(scheme)) return false;
  endpoint.remove_prefix(scheme.size());
  const auto colon = endpoint.find(':');
  if (colon >= INET_ADDRSTRLEN || endpoint.find('\0') != std::string_view::npos) {
    return false;
  }
  in_addr address{};
  if (inet_pton(AF_INET, std::string(endpoint.substr(0, colon)).c_str(), &address) != 1) {
    return false;
  }
  const auto host = ntohl(address.s_addr);
  if (!host || host == 0xffffffffU || (host & 0xf0000000U) == 0xe0000000U) return false;
  endpoint.remove_prefix(colon + 1);
  if (endpoint.empty() || endpoint.front() == '0') return false;
  std::uint16_t port = 0;
  const auto end = endpoint.data() + endpoint.size();
  const auto parsed = std::from_chars(endpoint.data(), end, port);
  return parsed.ec == std::errc{} && parsed.ptr == end && port != 0;
}

std::string PeerImagePolicy::TicketEntry(const std::string_view image) {
  return "naim-image:" + std::string(image);
}

std::string PeerImagePolicy::TransferProof(const std::string_view ticket_id,
                                           const std::string_view image,
                                           const std::string_view content_id,
                                           const std::string_view archive_hash) {
  return nlohmann::json::array(
      {"naim-peer-image-v1", ticket_id, image, content_id, archive_hash}).dump();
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

std::string PeerImagePolicy::RuntimeId(const std::string_view layer_pin,
                                       const std::string_view config_json) {
  using Json = nlohmann::json;
  if (layer_pin.empty()) return {};
  const auto config = Json::parse(config_json, nullptr, false);
  if (!config.is_object()) return {};

  // Keep the canonical form in sync with scripts/release/verify-peer-image.py.
  // Docker can materialize omitted fields as null or empty defaults.
  Json fields = Json::object();
  const auto string_array = [](const Json& value) {
    return value.is_array() && std::all_of(value.begin(), value.end(),
                                           [](const Json& item) { return item.is_string(); });
  };
  for (const auto* key : {"Entrypoint", "Cmd", "Env", "Shell"}) {
    const auto value = config.find(key);
    if (value == config.end() || value->is_null()) continue;
    if (!string_array(*value)) return {};
    if (!value->empty()) fields[key] = *value;
  }
  for (const auto* key : {"User", "WorkingDir", "StopSignal"}) {
    const auto value = config.find(key);
    if (value == config.end() || value->is_null()) continue;
    if (!value->is_string()) return {};
    if (!value->get_ref<const std::string&>().empty()) fields[key] = *value;
  }
  const auto check = config.find("Healthcheck");
  if (check != config.end() && !check->is_null()) {
    if (!check->is_object()) return {};
    for (const auto& [key, value] : check->items()) {
      if (key == "Test") {
        if (value.is_null()) continue;
        if (!string_array(value)) return {};
        if (value.empty()) continue;
      } else {
        if (key != "Interval" && key != "Timeout" && key != "Retries" &&
            key != "StartPeriod" && key != "StartInterval") return {};
        if (value.is_null()) continue;
        if (!value.is_number_integer() ||
            value.get<std::uint64_t>() > std::numeric_limits<std::int64_t>::max()) {
          return {};
        }
        if (value == 0) continue;
      }
      fields["Healthcheck"][key] = value;
    }
  }
  const Json normalized = {{"config", std::move(fields)}, {"layer_pin", std::string(layer_pin)},
                           {"version", 1}};
  return "sha256:" + naim::ComputeSha256Hex(normalized.dump());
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
