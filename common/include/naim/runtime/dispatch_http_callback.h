#pragma once

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <curl/curl.h>

namespace naim::dispatch_http {

using Headers = std::vector<std::pair<std::string, std::string>>;

struct Reply {
  int status_code = 0;
  std::string body;
};

inline std::size_t WriteReply(char* data, std::size_t size, std::size_t count, void* target) {
  auto& body = *static_cast<std::string*>(target);
  const auto bytes = size * count;
  if (bytes > 4096 - body.size()) return 0;
  try {
    body.append(data, bytes);
    return bytes;
  } catch (...) {
    return 0;
  }
}

inline std::optional<Reply> Post(const std::string& url, const std::string& body,
                                 const Headers& headers) {
  static const bool curl_ready = [] {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return false;
    const auto* version = curl_version_info(CURLVERSION_NOW);
    return version && (version->features & CURL_VERSION_ASYNCHDNS) != 0;
  }();
  if (!curl_ready || !url.starts_with("http://")) return std::nullopt;
  const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
  if (!curl) return std::nullopt;
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> list(nullptr, curl_slist_free_all);
  const auto append_header = [&](const std::string& line) {
    auto* next = curl_slist_append(list.get(), line.c_str());
    if (!next) return false;
    (void)list.release();
    list.reset(next);
    return true;
  };
  if (!append_header("Content-Type: application/json") || !append_header("Expect:"))
    return std::nullopt;
  for (const auto& [key, value] : headers) {
    if (!append_header(key + ": " + value)) return std::nullopt;
  }
  Reply reply;
  long status = 0;
  constexpr long timeout_ms = 250;
  if (curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
      curl_easy_setopt(curl.get(), CURLOPT_PROXY, "") != CURLE_OK ||
      curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "http") != CURLE_OK ||
      curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
      curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, timeout_ms) != CURLE_OK ||
      curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, timeout_ms) != CURLE_OK ||
      curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str()) != CURLE_OK ||
      curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, list.get()) != CURLE_OK ||
      curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.c_str()) != CURLE_OK ||
      curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, WriteReply) != CURLE_OK ||
      curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &reply.body) != CURLE_OK ||
      curl_easy_perform(curl.get()) != CURLE_OK ||
      curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status) != CURLE_OK)
    return std::nullopt;
  reply.status_code = static_cast<int>(status);
  return reply;
}

// Plane identifiers are DNS labels in desired state.
inline std::string CallbackUrl(const std::string& base, const std::string& plane,
                               const char* operation) {
  if (plane.empty() || plane.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos) return {};
  return base.substr(0, base.find_last_not_of('/') + 1) + "/api/v1/planes/" +
         plane + "/interaction/dispatch/" + operation;
}

}  // namespace naim::dispatch_http
