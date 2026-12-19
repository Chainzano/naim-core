#include "naim/control/host/runtime_proxy_request.h"

namespace naim::controller {

std::string RuntimeProxyRequest::MakeId(const std::string& prefix) {
  return prefix + "-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
}

}  // namespace naim::controller
