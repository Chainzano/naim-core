#pragma once

#include <algorithm>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/security/crypto_utils.h"

namespace naim {

inline constexpr char kDispatchReservationHeader[] = "x-naim-dispatch-reservation";
inline constexpr char kDispatchProofHeader[] = "x-naim-dispatch-proof";
inline constexpr char kDispatchExcludedHeader[] = "x-naim-dispatch-excluded";
inline constexpr char kDispatchClaimRelayPath[] = "/internal/dispatch/claim";
inline constexpr char kDispatchFinishRelayPath[] = "/internal/dispatch/finish";
inline constexpr std::size_t kMaxDispatchExcludedBytes = 8192;
inline constexpr std::string_view kDispatchShadowPrefix = "shadow ";
inline bool IsDispatchReservation(std::string_view value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](char ch) {
           return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
         });
}

inline bool IsDispatchReservationHeader(std::string_view value) {
  if (value.starts_with(kDispatchShadowPrefix))
    value.remove_prefix(kDispatchShadowPrefix.size());
  return IsDispatchReservation(value);
}

inline std::string DispatchReservationKey(const std::string& kv_key) {
  return kv_key.empty() ? "" : ComputeHmacSha256Hex(kv_key, "naim-dispatch-reservation-v1");
}

inline std::string SignDispatchReservation(
    const std::string& key, std::string_view stage, std::string_view capability,
    std::string_view replica, const std::string& body_digest) {
  return ComputeHmacSha256Hex(key, nlohmann::json::array(
      {stage, capability, replica, body_digest}).dump());
}

}  // namespace naim
