#pragma once

#include <optional>
#include <string>
#include <vector>

namespace naim::controller::serve_support {

class ControllerListenerPolicy final {
 public:
   // `internal_host`: the address of the controller for the containers. It can be empty.
   explicit ControllerListenerPolicy(std::string internal_host);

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

  std::string internal_host_;
};

}  // namespace naim::controller::serve_support
