#pragma once

#include <string>

namespace naim::client {

// The address of a controller, for example "https://naim.example.com" or
// "127.0.0.1:18080" (HTTP). It can have a path, which is before the path of
// each operation.
class ControllerAddress final {
 public:
  // Throws ClientRequestError, without the text of the address: a user can
  // write a password in it.
  explicit ControllerAddress(const std::string& address, int default_http_port = 0);

  bool UsesTls() const { return base_.starts_with("https://"); }

  // The URL of a path that starts with "/".
  std::string Url(const std::string& target) const;
  // The host name or the IP address, in lower case and without brackets.
  const std::string& Host() const { return host_; }

 private:
  std::string base_;
  std::string host_;
};

}  // namespace naim::client
