#pragma once

#include <optional>
#include <string>
#include <vector>

namespace naim::hostd {

struct NaimNodeConfig {
  std::string db_path = "var/controller.sqlite";
  std::string artifacts_root = "var/artifacts";
  std::string node_name;
  // The roles that the node asks for: compute, storage.
  std::vector<std::string> roles;
  std::string controller_url;
  std::string storage_root = "/var/lib/naim";
  std::optional<std::string> runtime_root;
  std::string state_root = "var/hostd-state";
  std::string compose_mode = "skip";
  std::optional<std::string> hostd_compose_file;
  std::optional<std::string> host_private_key;
  std::optional<std::string> controller_fingerprint;
  std::optional<std::string> onboarding_key;
  std::optional<std::string> onboarding_key_file;
  int inventory_scan_interval_sec = 3600;
  // 0: never.
  int managed_disk_trim_interval_sec = 3600;
};

class NodeConfigLoader {
 public:
  NaimNodeConfig Load(
      const std::optional<std::string>& config_arg,
      const char* argv0) const;

 private:
  std::optional<std::string> FindNodeConfigPath(const char* argv0) const;
};

}  // namespace naim::hostd
