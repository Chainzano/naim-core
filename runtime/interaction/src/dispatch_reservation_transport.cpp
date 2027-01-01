#include "dispatch_reservation_transport.h"

#include <chrono>
#include <iostream>
#include <memory>

#include <curl/curl.h>

#include "naim/http/controller_http_server_support.h"
#include "naim/runtime/dispatch_reservation_contract.h"
#include "naim/state/plane_runtime_token.h"

namespace naim::interaction_runtime {
namespace {

using Headers = std::vector<std::pair<std::string, std::string>>;
using nlohmann::json;

std::size_t WriteReply(char* data, std::size_t size, std::size_t count, void* target) {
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

std::optional<HttpResponse> Post(const std::string& url, const std::string& body,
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
  HttpResponse reply;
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

std::string JoinUrl(const std::string& base, std::string_view suffix) {
  return base.substr(0, base.find_last_not_of('/') + 1) + std::string(suffix);
}

bool Bind(const InteractionRuntimeConfig& config, const std::string& reservation,
          std::string_view excluded, bool shadow, const std::string& body, Headers& headers) {
  if (excluded.size() > naim::kMaxDispatchExcludedBytes) return false;
  const auto key = naim::DispatchReservationKey(
      naim::ComputeHmacSha256Hex(config.direct_proxy_token, "naim-infer-kv-v1"));
  const auto digest = naim::ComputeSha256Hex(body);
  Headers preview_headers{{naim::kDispatchReservationHeader, reservation},
                          {naim::kDispatchProofHeader, naim::SignDispatchReservation(
                              key, "prepare", reservation, excluded, digest)}};
  if (!excluded.empty())
    preview_headers.emplace_back(naim::kDispatchExcludedHeader, excluded);
  const auto preview = Post(
      JoinUrl(config.upstream_base, "/chat/completions/dispatch/prepare"), body,
      preview_headers);
  if (!preview || preview->status_code != 200) return false;
  const auto choice = json::parse(preview->body, nullptr, false);
  if (!choice.is_object() || !choice.value("replica", json{}).is_string() ||
      !choice.value("nonce", json{}).is_string()) return false;
  const auto& replica = choice.at("replica").get_ref<const std::string&>();
  const auto& nonce = choice.at("nonce").get_ref<const std::string&>();
  if (replica.empty() || replica.size() > 255 || (!shadow && nonce.empty())) return false;
  const auto capability = shadow ? reservation.substr(naim::kDispatchShadowPrefix.size())
                                 : reservation;
  const auto bound = Post(
      JoinUrl(config.controller_url, "/api/v1/planes/" +
          naim::controller::ControllerHttpServerSupport::UrlEncode(config.plane_name) +
          "/interaction/dispatch/bind"),
      json{{"replica", replica}}.dump(), {{"Authorization", "Bearer " + capability}});
  if (!bound || bound->status_code != 204) return false;
  if (!shadow) {
    const auto proof = naim::SignDispatchReservation(
        key, "execute", reservation, replica + ":" + nonce, digest);
    headers.emplace_back(naim::kDispatchReservationHeader, reservation);
    headers.emplace_back(naim::kDispatchProofHeader, proof);
  }
  return true;
}

}  // namespace

bool PrepareDispatchReservation(
    const HttpRequest& request, const InteractionRuntimeConfig& config,
    bool local_raw_execution, const std::string& body, Headers& headers) {
  if (local_raw_execution || config.direct_proxy_token.empty()) return true;
  const auto caller = request.headers.find("x-naim-interaction-direct-proxy-token");
  if (caller == request.headers.end() ||
      !naim::PlaneRuntimeTokenMatches(caller->second, config.direct_proxy_token))
    return true;
  const auto reservation = request.headers.find(naim::kDispatchReservationHeader);
  if (reservation == request.headers.end() ||
      !naim::IsDispatchReservationHeader(reservation->second))
    return true;
  const bool shadow = std::string_view(reservation->second).starts_with(naim::kDispatchShadowPrefix);
  const auto excluded_header = request.headers.find(naim::kDispatchExcludedHeader);
  const auto excluded = excluded_header == request.headers.end()
      ? std::string_view{} : std::string_view(excluded_header->second);
  const auto start = std::chrono::steady_clock::now();
  bool confirmed = false;
  try {
    confirmed = Bind(config, reservation->second, excluded, shadow, body, headers);
  } catch (const std::exception&) {
    // Keep shadow observational even when an upstream transport fails.
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start).count();
  std::clog << "[naim-interaction] dispatch bind shadow=" + std::to_string(shadow) +
      " confirmed=" + std::to_string(confirmed) + " elapsed_ms=" + std::to_string(elapsed) + '\n';
  return shadow || confirmed;
}

}  // namespace naim::interaction_runtime
