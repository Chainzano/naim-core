#include "naim/host/config/node_config_loader.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <vector>

#include <nlohmann/json.hpp>

namespace naim::hostd {
namespace {

using nlohmann::json;

constexpr const char* kDefaultNodeConfigRelativePath = "config/naim-node-config.json";

std::string Trim(const std::string& value) {
  std::size_t begin = 0;
  while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }
  std::size_t end = value.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return value.substr(begin, end - begin);
}

std::string UnquoteTomlValue(const std::string& value) {
  const std::string trimmed = Trim(value);
  if (trimmed.size() >= 2 && trimmed.front() == '"' && trimmed.back() == '"') {
    return trimmed.substr(1, trimmed.size() - 2);
  }
  return trimmed;
}

NaimNodeConfig LoadGeneratedTomlConfig(const std::filesystem::path& config_path) {
  std::ifstream input(config_path);
  if (!input.is_open()) {
    throw std::runtime_error(
        "failed to open naim node config file '" + config_path.string() + "'");
  }

  NaimNodeConfig config;
  std::string section;
  std::string line;
  while (std::getline(input, line)) {
    const std::string trimmed = Trim(line);
    if (trimmed.empty() || trimmed.front() == '#') {
      continue;
    }
    if (trimmed.size() >= 3 && trimmed.front() == '[' && trimmed.back() == ']') {
      section = trimmed.substr(1, trimmed.size() - 2);
      continue;
    }
    const std::size_t equals = trimmed.find('=');
    if (equals == std::string::npos) {
      continue;
    }
    const std::string key = Trim(trimmed.substr(0, equals));
    const std::string value = UnquoteTomlValue(trimmed.substr(equals + 1));
    if (section == "controller") {
      if (key == "db_path") {
        config.db_path = value;
      } else if (key == "artifacts_root") {
        config.artifacts_root = value;
      }
      continue;
    }
    if (section != "hostd") {
      continue;
    }
    if (key == "node_name") {
      config.node_name = value;
    } else if (key == "roles") {
      std::istringstream roles(value);
      for (std::string role; std::getline(roles, role, ',');) {
        config.roles.push_back(Trim(role));
      }
    } else if (key == "controller_url") {
      config.controller_url = value;
    } else if (key == "onboarding_key") {
      config.onboarding_key = value;
    } else if (key == "onboarding_key_file") {
      config.onboarding_key_file = value;
    } else if (key == "storage_root") {
      config.storage_root = value;
    } else if (key == "runtime_root") {
      config.runtime_root = value;
    } else if (key == "state_root") {
      config.state_root = value;
    } else if (key == "compose_mode") {
      config.compose_mode = value;
    } else if (key == "compose_file") {
      config.hostd_compose_file = value;
    } else if (key == "host_private_key") {
      config.host_private_key = value;
    } else if (key == "trusted_controller_fingerprint") {
      config.controller_fingerprint = value;
    } else if (key == "inventory_scan_interval_sec") {
      config.inventory_scan_interval_sec = std::stoi(value);
    } else if (key == "managed_disk_trim_interval_sec") {
      config.managed_disk_trim_interval_sec = std::stoi(value);
    }
  }
  return config;
}

}  // namespace

std::optional<std::string> NodeConfigLoader::FindNodeConfigPath(const char* argv0) const {
  std::vector<std::filesystem::path> candidates;
  candidates.emplace_back(std::filesystem::current_path() / kDefaultNodeConfigRelativePath);

  if (argv0 != nullptr && *argv0 != '\0') {
    std::error_code error;
    const std::filesystem::path executable_path = std::filesystem::absolute(argv0, error);
    if (!error) {
      std::filesystem::path current = executable_path.parent_path();
      for (int depth = 0; depth < 4 && !current.empty(); ++depth) {
        candidates.emplace_back(current / kDefaultNodeConfigRelativePath);
        current = current.parent_path();
      }
    }
  }

  for (const auto& candidate : candidates) {
    std::error_code error;
    if (std::filesystem::exists(candidate, error) && !error) {
      return candidate.lexically_normal().string();
    }
  }
  return std::nullopt;
}

NaimNodeConfig NodeConfigLoader::Load(
    const std::optional<std::string>& config_arg,
    const char* argv0) const {
  std::optional<std::filesystem::path> config_path;
  bool explicit_path = false;

  if (config_arg.has_value()) {
    config_path = *config_arg;
    explicit_path = true;
  } else if (const char* env_path = std::getenv("NAIM_NODE_CONFIG_PATH");
             env_path != nullptr && *env_path != '\0') {
    config_path = env_path;
    explicit_path = true;
  } else if (const auto discovered_path = FindNodeConfigPath(argv0); discovered_path.has_value()) {
    config_path = *discovered_path;
  }

  if (!config_path.has_value()) {
    return {};
  }

  if (!std::filesystem::exists(*config_path)) {
    if (explicit_path) {
      throw std::runtime_error(
          "naim node config file not found: " + config_path->string());
    }
    return {};
  }

  if (config_path->extension() == ".toml") {
    return LoadGeneratedTomlConfig(*config_path);
  }

  std::ifstream input(*config_path);
  if (!input.is_open()) {
    throw std::runtime_error(
        "failed to open naim node config file '" + config_path->string() + "'");
  }

  const json value = json::parse(input, nullptr, true, true);
  if (!value.is_object()) {
    throw std::runtime_error(
        "naim node config must be a JSON object: " + config_path->string());
  }

  NaimNodeConfig config;
  if (value.contains("controller") && value.at("controller").is_object()) {
    const auto& controller = value.at("controller");
    if (controller.contains("db_path") && controller.at("db_path").is_string()) {
      config.db_path = controller.at("db_path").get<std::string>();
    }
    if (controller.contains("artifacts_root") && controller.at("artifacts_root").is_string()) {
      config.artifacts_root = controller.at("artifacts_root").get<std::string>();
    }
  }
  if (value.contains("hostd") && value.at("hostd").is_object()) {
    const auto& hostd = value.at("hostd");
    if (hostd.contains("node_name") && hostd.at("node_name").is_string()) {
      config.node_name = hostd.at("node_name").get<std::string>();
    }
    if (hostd.contains("roles")) {
      config.roles = hostd.at("roles").get<std::vector<std::string>>();
    }
    if (hostd.contains("controller_url") && hostd.at("controller_url").is_string()) {
      config.controller_url = hostd.at("controller_url").get<std::string>();
    }
    if (hostd.contains("onboarding_key") && hostd.at("onboarding_key").is_string()) {
      config.onboarding_key = hostd.at("onboarding_key").get<std::string>();
    }
    if (hostd.contains("onboarding_key_file") &&
        hostd.at("onboarding_key_file").is_string()) {
      config.onboarding_key_file =
          hostd.at("onboarding_key_file").get<std::string>();
    }
    if (hostd.contains("runtime_root") && hostd.at("runtime_root").is_string()) {
      config.runtime_root = hostd.at("runtime_root").get<std::string>();
    }
    if (hostd.contains("state_root") && hostd.at("state_root").is_string()) {
      config.state_root = hostd.at("state_root").get<std::string>();
    }
    if (hostd.contains("compose_mode") && hostd.at("compose_mode").is_string()) {
      config.compose_mode = hostd.at("compose_mode").get<std::string>();
    }
    if (hostd.contains("compose_file") && hostd.at("compose_file").is_string()) {
      config.hostd_compose_file = hostd.at("compose_file").get<std::string>();
    }
    if (hostd.contains("host_private_key") && hostd.at("host_private_key").is_string()) {
      config.host_private_key = hostd.at("host_private_key").get<std::string>();
    }
    if (hostd.contains("trusted_controller_fingerprint") &&
        hostd.at("trusted_controller_fingerprint").is_string()) {
      config.controller_fingerprint =
          hostd.at("trusted_controller_fingerprint").get<std::string>();
    }
    if (hostd.contains("storage_root") && hostd.at("storage_root").is_string()) {
      config.storage_root = hostd.at("storage_root").get<std::string>();
    }
  }
  if (value.contains("paths")) {
    if (!value.at("paths").is_object()) {
      throw std::runtime_error(
          "naim node config field 'paths' must be an object: " + config_path->string());
    }
    const auto& paths = value.at("paths");
    if (paths.contains("storage_root")) {
      if (!paths.at("storage_root").is_string()) {
        throw std::runtime_error(
            "naim node config field 'paths.storage_root' must be a string: " +
            config_path->string());
      }
      config.storage_root = paths.at("storage_root").get<std::string>();
    }
  } else if (value.contains("storage_root")) {
    if (!value.at("storage_root").is_string()) {
      throw std::runtime_error(
          "naim node config field 'storage_root' must be a string: " +
          config_path->string());
    }
    config.storage_root = value.at("storage_root").get<std::string>();
  }

  return config;
}

}  // namespace naim::hostd
