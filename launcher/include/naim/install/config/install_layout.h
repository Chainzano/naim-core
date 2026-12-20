#pragma once

#include <filesystem>
#include <optional>

namespace naim::launcher {

namespace fs = std::filesystem;

struct InstallLayout {
  fs::path config_path = "/etc/naim-node/config.toml";
  fs::path state_root = "/var/lib/naim-node";
  fs::path log_root = "/var/log/naim-node";
  fs::path systemd_dir = "/etc/systemd/system";
  // The root folder of the computer that gets the files for the isolation of containers.
  // Empty: the installation cannot write there.
  std::optional<fs::path> host_root;
};

class InstallLayoutResolver {
 public:
  std::optional<fs::path> InstallRootOverride() const;
  InstallLayout DefaultInstallLayout() const;
  fs::path DefaultArtifactsRoot() const;
  bool IsUserServiceLayout(const InstallLayout& layout) const;
};

}  // namespace naim::launcher
