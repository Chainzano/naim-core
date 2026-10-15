#pragma once

#include <optional>
#include <string>
#include <vector>

namespace naim::controller::serve_support {

class ControllerListenerPolicy final {
 public:
   std::vector<std::string>
   AdditionalListenHosts(const std::string &primary,
                         const std::optional<std::string> &internal) const;
   bool
   WebGatewayRoutesEnabledForListener(const std::string &listen_host) const;

 private:
  static std::string LowercaseCopy(std::string value);
  static bool IsLoopbackHost(const std::string& host);
  static bool IsWildcardHost(const std::string& host);
  static bool IsPrivateIpv4Host(const std::string& host);
};

}  // namespace naim::controller::serve_support
