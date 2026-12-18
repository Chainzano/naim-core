#pragma once
#include "naim/connector/connector_store.h"
#include <functional>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>

namespace naim::connector_server {
// Routes are installed locally. A task message cannot register a node, change
// an endpoint or replace a key. The relay never opens the sealed task payload.
class ConnectorRelay final {
public:
  using Json = nlohmann::json;
  using Transport = std::function<Json(const std::string &, const Json &)>;
  ConnectorRelay(const Json &routes, const std::string &database,
                 int history_limit, Transport transport = {});
  Json Forward(const Json &envelope);

private:
  Json routes_;
  ConnectorStore store_;
  Transport transport_;
  std::mutex mutex_;
  std::map<std::string, std::pair<std::int64_t, int>> rates_;
};
} // namespace naim::connector_server
