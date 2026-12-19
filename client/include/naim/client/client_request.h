#pragma once

#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace naim::client {

// One call of an operation.
struct ClientRequest {
  // For example "planes.start".
  std::string operation;
  // The arguments of the path, for example {"id", "my-plane"}. "path" is the
  // rest of the path of an operation that forwards requests: "a/b" or "".
  std::map<std::string, std::string> arguments = {};
  // The registry does not describe the query, so the client does not check it.
  std::vector<std::pair<std::string, std::string>> query = {};
  std::optional<nlohmann::json> body = std::nullopt;
  // Only for an operation that forwards requests of all methods.
  std::string method = {};
};

}  // namespace naim::client
