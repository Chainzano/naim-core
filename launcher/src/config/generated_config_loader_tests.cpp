#include "naim/install/config/generated_config_loader.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

}  // namespace

int generated_config_loader_tests() {
  namespace fs = std::filesystem;
  const fs::path temp_path =
    fs::temp_directory_path() / "naim-generated-config-loader-tests.toml";
  {
    std::ofstream output(temp_path);
    output << "[hostd]\n";
    output << "node_name = \"local-hostd\"\n";
    output << "storage_root = \"/tmp/naim-storage-from-generated-config\"\n";
    output << "runtime_root = \"/tmp/naim-runtime\"\n";
    output << "state_root = \"/tmp/naim-state\"\n";
    output << "onboarding_key_file = \"/tmp/naim-onboarding.key\"\n";
    output << "managed_disk_trim_interval_sec = 43200\n";
  }

  const naim::launcher::InstallLayoutResolver install_layout_resolver;
  const naim::launcher::GeneratedConfigLoader loader(install_layout_resolver);
  const auto config = loader.Load(temp_path);
  Expect(
    config.hostd.storage_root.has_value(),
    "generated hostd config should expose storage_root");
  Expect(
    config.hostd.storage_root->string() ==
      "/tmp/naim-storage-from-generated-config",
    "generated hostd config should preserve storage_root");
  Expect(config.hostd.onboarding_key_file.has_value() &&
             config.hostd.onboarding_key_file->string() ==
                 "/tmp/naim-onboarding.key",
         "generated hostd config should preserve onboarding_key_file");
  Expect(config.hostd.managed_disk_trim_interval_sec.has_value() &&
             *config.hostd.managed_disk_trim_interval_sec == 43200,
         "generated hostd config should preserve managed disk trim interval");

  std::error_code cleanup_error;
  fs::remove(temp_path, cleanup_error);
  std::cout << "generated config loader tests passed\n";
  return 0;
}
