#pragma once

#include <map>
#include <nlohmann/json.hpp>
#include <string>

namespace naim::client {

// The answer of the controller, also when it refuses the operation.
class ClientResponse final {
 public:
  bool Succeeded() const;
  // Throws ClientTransportError if the body is not JSON. null: no body.
  nlohmann::json Json() const;

  int status = 0;
  // The names are in lower case.
  std::map<std::string, std::string> headers;
  std::string body;
};

}  // namespace naim::client
