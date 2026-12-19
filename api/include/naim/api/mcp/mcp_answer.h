#pragma once

#include <nlohmann/json.hpp>
#include <optional>

namespace naim::controller {

struct McpAnswer {
  // For an answer over HTTP.
  int status = 200;
  // The JSON-RPC message. nullopt: the client waits for no answer.
  std::optional<nlohmann::json> body = std::nullopt;
};

}  // namespace naim::controller
