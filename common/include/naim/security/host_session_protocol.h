#pragma once

#include <string>

namespace naim {
inline std::string
HostSessionOpenMessage(const std::string &node, const std::string &client,
                       const std::string &timestamp, const std::string &nonce,
                       bool force_rekey, bool supports_resume) {
  return "hostd-session-open-v2\n" + node + "\n" + client + "\n" + timestamp +
         "\n" + nonce + "\n" + (force_rekey ? "1" : "0") + "\n" +
         (supports_resume ? "1" : "0");
}
} // namespace naim
