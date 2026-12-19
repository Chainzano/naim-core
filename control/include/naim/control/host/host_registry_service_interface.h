#pragma once

#include <optional>
#include <string>

namespace naim::controller {

class IHostRegistryService {
 public:
  virtual ~IHostRegistryService() = default;

  virtual int ShowHosts(const std::optional<std::string>& node_name) const = 0;
  virtual int ProvisionHost(const std::string& node_name) const = 0;
  virtual int RevokeHost(
      std::ostream& out,
      const std::string& node_name,
      const std::optional<std::string>& status_message) const = 0;
  virtual int RotateHostKey(
      std::ostream& out,
      const std::string& node_name,
      const std::string& public_key_base64,
      const std::optional<std::string>& status_message) const = 0;
  virtual int ResetHostOnboarding(
      const std::string& node_name,
      const std::optional<std::string>& status_message) const = 0;
  virtual int SetHostStorageRole(
      const std::string& node_name,
      bool enabled,
      const std::optional<std::string>& status_message) const = 0;
  virtual int StartManagedReleaseRollout(
      const std::string& manifest_path,
      const std::optional<std::string>& status_message) const = 0;
};

}  // namespace naim::controller
