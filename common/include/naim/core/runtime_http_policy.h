#pragma once

#include <chrono>
#include <string_view>

namespace naim::core {

// Search alone can use 45 seconds, followed by page fetches and rendering.
inline constexpr auto kWebGatewayResponseTimeout = std::chrono::seconds(120);
inline constexpr auto kRuntimeProxyQueueAllowance = std::chrono::seconds(10);
inline constexpr auto kRuntimeResponseTimeout = std::chrono::seconds(30);

inline auto WebGatewayResponseTimeout(std::string_view method) {
  return method == "GET" ? kRuntimeResponseTimeout : kWebGatewayResponseTimeout;
}

// The error of a runtime request whose target service is not applied on the
// node now: its plane is stopped or is being applied.
inline constexpr std::string_view kRuntimeTargetNotApplied = "is not applied on this node";

inline bool IsRuntimeRequestAssignment(std::string_view type) {
  return type == "runtime-http-proxy" || type == "knowledge-vault-http-proxy";
}

} // namespace naim::core
