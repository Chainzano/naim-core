#pragma once

#include <string>

namespace naim::controller {

struct ControllerEndpointTarget {
  std::string raw;
  std::string host;
  int port = 0;
  std::string base_path;
  std::string node_name;
  bool route_via_hostd_proxy = false;
  std::string route_mode = "direct-runtime";
  std::string direct_proxy_token;
};

}  // namespace naim::controller
