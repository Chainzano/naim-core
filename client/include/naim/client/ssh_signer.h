#pragma once

#include <string>

namespace naim::client {

// The SSH key of a user.
class SshSigner {
 public:
  virtual ~SshSigner() = default;

  // For example "SHA256:...".
  virtual std::string Fingerprint() = 0;
  // The signature of `ssh-keygen -Y sign`.
  virtual std::string Sign(const std::string& message, const std::string& signature_namespace) = 0;
};

}  // namespace naim::client
