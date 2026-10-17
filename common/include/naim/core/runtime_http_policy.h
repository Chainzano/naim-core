#pragma once

#include <chrono>
#include <string_view>

namespace naim::core {

// Search alone can use 45 seconds, followed by page fetches and rendering.
inline constexpr auto kWebGatewayResponseTimeout = std::chrono::seconds(120);
inline constexpr auto kRuntimeProxyQueueAllowance = std::chrono::seconds(10);

inline bool IsRuntimeRequestAssignment(std::string_view type) {
  return type == "runtime-http-proxy" || type == "knowledge-vault-http-proxy";
}

} // namespace naim::core
