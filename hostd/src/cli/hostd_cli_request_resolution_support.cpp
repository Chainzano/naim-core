#include "naim/host/cli/hostd_cli_request_resolution_support.h"

#include <cctype>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace {

std::optional<std::string> ReadSecretFile(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open())
    return std::nullopt;
  std::ostringstream buffer;
  buffer << input.rdbuf();
  auto value = buffer.str();
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.back())) != 0)
    value.pop_back();
  if (value.empty())
    throw std::runtime_error("onboarding key file is empty: '" + path + "'");
  return value;
}

}  // namespace

namespace naim::hostd {

HostdCliNodeStateRequest HostdCliRequestResolutionSupport::ResolveNodeStateRequest(
    const HostdCommandLine& command_line,
    const std::string& node_name) const {
  HostdCliNodeStateRequest request;
  request.node_name = node_name;
  request.state_root = command_line.ResolveStateRoot(command_line.state_root());
  return request;
}

HostdCliCommonRequest HostdCliRequestResolutionSupport::ResolveCommonRequest(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  HostdCliCommonRequest request;
  const auto state_request = ResolveNodeStateRequest(command_line, node_name);
  request.node_name = state_request.node_name;
  request.storage_root = command_line.storage_root().value_or(node_config.storage_root);
  request.runtime_root =
      command_line.runtime_root().has_value() ? command_line.runtime_root()
                                              : node_config.runtime_root;
  request.state_root =
      command_line.state_root().value_or(node_config.state_root);
  return request;
}

HostdCliStateOpsRequest HostdCliRequestResolutionSupport::ResolveStateOpsRequest(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  HostdCliStateOpsRequest request;
  request.common = ResolveCommonRequest(command_line, node_config, node_name);
  request.db_path = command_line.db().value_or(node_config.db_path);
  request.artifacts_root =
      command_line.artifacts_root().value_or(node_config.artifacts_root);
  request.compose_mode = command_line.ResolveComposeMode(
      command_line.compose_mode_raw().has_value()
          ? command_line.compose_mode_raw()
          : std::optional<std::string>(node_config.compose_mode));
  return request;
}

HostdCliAssignmentRequest HostdCliRequestResolutionSupport::ResolveAssignmentRequest(
    const HostdCommandLine& command_line,
    const NaimNodeConfig& node_config,
    const std::string& node_name) const {
  HostdCliAssignmentRequest request;
  request.common = ResolveCommonRequest(command_line, node_config, node_name);
  request.db_path = command_line.db();
  request.controller_url =
      command_line.controller().has_value()
          ? command_line.controller()
          : (node_config.controller_url.empty()
                 ? std::optional<std::string>{}
                 : std::optional<std::string>(node_config.controller_url));
  request.host_private_key_path =
      command_line.host_private_key().has_value() ? command_line.host_private_key()
                                                  : node_config.host_private_key;
  request.controller_fingerprint =
      command_line.controller_fingerprint().has_value()
          ? command_line.controller_fingerprint()
          : node_config.controller_fingerprint;
  request.onboarding_key_file = command_line.onboarding_key_file().has_value()
                                    ? command_line.onboarding_key_file()
                                    : node_config.onboarding_key_file;
  if (command_line.onboarding_key().has_value()) {
    request.onboarding_key = command_line.onboarding_key();
  } else if (request.onboarding_key_file.has_value()) {
    request.onboarding_key = ReadSecretFile(*request.onboarding_key_file);
    if (!request.onboarding_key.has_value())
      request.onboarding_key_file.reset();
  } else {
    request.onboarding_key = node_config.onboarding_key;
  }
  request.hostd_compose_file = node_config.hostd_compose_file;
  request.compose_mode = command_line.ResolveComposeMode(
      command_line.compose_mode_raw().has_value()
          ? command_line.compose_mode_raw()
          : std::optional<std::string>(node_config.compose_mode));
  return request;
}

}  // namespace naim::hostd
