#pragma once

#include "naim/connector/connector_server.h"

namespace naim::connector_server {

class ConnectorRuntimeConfigLoader final {
 public:
  ConnectorRuntimeConfig LoadFromEnvironment() const;

 private:
  static std::string GetEnvOr(const char* name, const char* fallback);
  static int GetEnvIntOr(const char* name, int fallback);
};

}  // namespace naim::knowledge_runtime
