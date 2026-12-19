#pragma once

#include <chrono>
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
  // The client refuses a field that the operation does not have.
  std::vector<std::pair<std::string, std::string>> query = {};
  std::optional<nlohmann::json> body = std::nullopt;
  // Only for an operation that forwards requests of all methods.
  std::string method = {};
  // The person for whom a service account sends the request. The operations of
  // the chat, the memory, the jobs and the skills of a plane read it, and the
  // synchronization of the knowledge. Other operations ignore it.
  std::optional<std::string> subject_id = std::nullopt;
  // For the complete request. The shorter one of this limit and
  // ClientOptions::timeout applies. It is not for a stream of events.
  std::optional<std::chrono::milliseconds> timeout = std::nullopt;
};

}  // namespace naim::client
