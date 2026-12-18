#pragma once

#include <string>

namespace naim::operations {

// A route of the HTTP API that is not an operation of the platform.
struct ExemptRoute {
  // "<category>.<name>", for example "node-agent.register".
  std::string name;
  std::string category;
  std::string method;
  std::string path;
  std::string reason;
};

}  // namespace naim::operations
