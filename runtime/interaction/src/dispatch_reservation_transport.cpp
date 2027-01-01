#include "dispatch_reservation_transport.h"

#include <chrono>
#include <iostream>
#include "naim/runtime/dispatch_http_callback.h"
#include "naim/runtime/dispatch_reservation_contract.h"
#include "naim/runtime/scheduling_telemetry.h"
#include "naim/state/plane_runtime_token.h"

namespace naim::interaction_runtime {
namespace {

using Headers = std::vector<std::pair<std::string, std::string>>;
using nlohmann::json;

std::string JoinUrl(const std::string& base, std::string_view suffix) {
  return base.substr(0, base.find_last_not_of('/') + 1) + std::string(suffix);
}

bool Bind(const InteractionRuntimeConfig& config, const std::string& reservation,
          std::string_view excluded, bool shadow, const std::string& body,
          const std::string& request_id, Headers& headers) {
  if (excluded.size() > naim::kMaxDispatchExcludedBytes) return false;
  const auto key = naim::DispatchReservationKey(
      naim::ComputeHmacSha256Hex(config.direct_proxy_token, "naim-infer-kv-v1"));
  const auto digest = naim::ComputeSha256Hex(body);
  Headers preview_headers{{naim::kDispatchReservationHeader, reservation},
                          {naim::kDispatchProofHeader, naim::SignDispatchReservation(
                              key, "prepare", reservation, excluded, digest)}};
  preview_headers.emplace_back(naim::kSchedulingRequestHeader, request_id);
  if (!excluded.empty())
    preview_headers.emplace_back(naim::kDispatchExcludedHeader, excluded);
  const auto preview = naim::dispatch_http::Post(
      JoinUrl(config.upstream_base, "/chat/completions/dispatch/prepare"), body,
      preview_headers);
  if (!preview || preview->status_code != 200) return false;
  const auto choice = json::parse(preview->body, nullptr, false);
  if (!choice.is_object() || !choice.value("replica", json{}).is_string() ||
      !choice.value("nonce", json{}).is_string()) return false;
  const auto& replica = choice.at("replica").get_ref<const std::string&>();
  const auto& nonce = choice.at("nonce").get_ref<const std::string&>();
  if (replica.empty() || replica.size() > 255 || (!shadow &&
      (nonce.size() != 24 || choice.value("claims_supported", json(false)) != true)))
    return false;
  const auto capability = shadow ? reservation.substr(naim::kDispatchShadowPrefix.size())
                                 : reservation;
  Headers bind_headers{{"Authorization", "Bearer " + capability}};
  bind_headers.emplace_back(naim::kSchedulingRequestHeader, request_id);
  const auto bound = naim::dispatch_http::Post(
      naim::dispatch_http::CallbackUrl(config.controller_url, config.plane_name, "bind"),
      json{{"replica", replica}, {"nonce", nonce}, {"digest", digest}}.dump(),
      bind_headers);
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

int RelayDispatchEvent(const HttpRequest& request, const InteractionRuntimeConfig& config,
                       const char* event) {
  const auto auth = request.headers.find("authorization");
  const auto proof = request.headers.find(naim::kDispatchProofHeader);
  if (config.direct_proxy_token.empty() || auth == request.headers.end() ||
      !auth->second.starts_with("Bearer ") || proof == request.headers.end()) return 401;
  const auto capability = auth->second.substr(7);
  if (!naim::IsDispatchReservation(capability) || !naim::IsDispatchReservation(proof->second))
    return 401;
  if (request.body.size() > 1024) return 400;
  const auto body = json::parse(request.body, nullptr, false);
  if (!body.is_object() || body.size() != 3 || !body.value("replica", json{}).is_string() ||
      !body.value("nonce", json{}).is_string() || !body.value("digest", json{}).is_string())
    return 400;
  const auto replica = body.at("replica").get<std::string>();
  const auto nonce = body.at("nonce").get<std::string>();
  const auto digest = body.at("digest").get<std::string>();
  if (replica.empty() || replica.size() > 255 || nonce.size() != 24 ||
      !naim::IsDispatchReservation(digest)) return 400;
  const auto key = naim::DispatchReservationKey(
      naim::ComputeHmacSha256Hex(config.direct_proxy_token, "naim-infer-kv-v1"));
  if (!naim::PlaneRuntimeTokenMatches(proof->second, naim::SignDispatchReservation(
          key, event, capability, replica + ":" + nonce, digest))) return 403;
  Headers claim_headers{{"Authorization", auth->second}};
  if (const auto id = request.headers.find("x-naim-request-id"); id != request.headers.end() &&
      naim::IsSchedulingRequestId(id->second)) {
    claim_headers.emplace_back(naim::kSchedulingRequestHeader, id->second);
  }
  const auto claim = naim::dispatch_http::Post(
      naim::dispatch_http::CallbackUrl(config.controller_url, config.plane_name, event),
      request.body, claim_headers);
  if (!claim || (claim->status_code != 204 && claim->status_code != 409)) return 503;
  return claim->status_code;
}

bool PrepareDispatchReservation(
    const HttpRequest& request, const InteractionRuntimeConfig& config,
    bool local_raw_execution, const std::string& body, Headers& headers) {
  const auto id = request.headers.find("x-naim-request-id");
  const auto request_id = naim::SchedulingRequestId(
      id != request.headers.end() ? std::string_view(id->second) : std::string_view{});
  headers.emplace_back(naim::kSchedulingRequestHeader, request_id);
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
    confirmed = Bind(config, reservation->second, excluded, shadow, body,
                     request_id, headers);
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
