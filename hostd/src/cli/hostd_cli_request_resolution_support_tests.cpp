#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/host/cli/hostd_cli_request_resolution_support.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

}  // namespace

int hostd_cli_request_resolution_support_tests() {
  naim::hostd::HostdCliRequestResolutionSupport support;
  naim::hostd::NaimNodeConfig node_config;
  node_config.db_path = "/srv/naim/controller.sqlite";
  node_config.artifacts_root = "/srv/naim/artifacts";
  node_config.storage_root = "/srv/naim";
  node_config.runtime_root = "/srv/naim/runtime";
  node_config.state_root = "/srv/naim/state";
  node_config.compose_mode = "exec";
  node_config.controller_url = "http://controller.internal:18080";
  node_config.host_private_key = "/srv/naim/keys/hostd.key.b64";
  node_config.controller_fingerprint = "sha256:configured";
  node_config.onboarding_key = "configured-token";
  node_config.hostd_compose_file = "/srv/naim/hostd/docker-compose.yml";

  {
    char command[] = "show-local-state";
    char node_flag[] = "--node";
    char node_value[] = "gamma";
    char state_flag[] = "--state-root";
    char state_value[] = "/tmp/local-state";
    char* argv[] = {
      command,
      command,
      node_flag,
      node_value,
      state_flag,
      state_value,
    };
    const naim::hostd::HostdCommandLine command_line(6, argv);
    const auto request = support.ResolveNodeStateRequest(command_line, "gamma");
    Expect(request.node_name == "gamma", "node state request should preserve node name");
    Expect(
      request.state_root == "/tmp/local-state",
      "node state request should resolve state root");
    std::cout << "ok: hostd-cli-request-resolution-node-state\n";
  }

  {
    char command[] = "show-state-ops";
    char node_flag[] = "--node";
    char node_value[] = "alpha";
    char db_flag[] = "--db";
    char db_value[] = "/tmp/controller.sqlite";
    char artifacts_flag[] = "--artifacts-root";
    char artifacts_value[] = "/tmp/artifacts";
    char runtime_flag[] = "--runtime-root";
    char runtime_value[] = "/tmp/runtime";
    char state_flag[] = "--state-root";
    char state_value[] = "/tmp/state";
    char compose_flag[] = "--compose-mode";
    char compose_value[] = "exec";
    char* argv[] = {
      command,
      command,
      node_flag,
      node_value,
      db_flag,
      db_value,
      artifacts_flag,
      artifacts_value,
      runtime_flag,
      runtime_value,
      state_flag,
      state_value,
      compose_flag,
      compose_value,
    };
    const naim::hostd::HostdCommandLine command_line(14, argv);
    const auto request =
      support.ResolveStateOpsRequest(command_line, node_config, "alpha");
    Expect(request.common.node_name == "alpha", "node name should be preserved");
    Expect(request.common.storage_root == "/srv/naim", "storage root should come from config");
    Expect(
      request.common.runtime_root.has_value() &&
        *request.common.runtime_root == "/tmp/runtime",
      "runtime root should be resolved");
    Expect(request.common.state_root == "/tmp/state", "state root should be resolved");
    Expect(request.db_path == "/tmp/controller.sqlite", "db path should be resolved");
    Expect(request.artifacts_root == "/tmp/artifacts", "artifacts root should be resolved");
    Expect(
      request.compose_mode == naim::hostd::ComposeMode::Exec,
      "compose mode should be resolved");
    std::cout << "ok: hostd-cli-request-resolution-state-ops\n";
  }

  {
    char command[] = "apply-next-assignment";
    char node_flag[] = "--node";
    char node_value[] = "beta";
    char controller_flag[] = "--controller";
    char controller_value[] = "http://127.0.0.1:28081";
    char key_flag[] = "--host-private-key";
    char key_value[] = "/tmp/hostd.key";
    char fingerprint_flag[] = "--controller-fingerprint";
    char fingerprint_value[] = "sha256:abc";
    char onboarding_flag[] = "--onboarding-key";
    char onboarding_value[] = "token";
    char* argv[] = {
      command,
      command,
      node_flag,
      node_value,
      controller_flag,
      controller_value,
      key_flag,
      key_value,
      fingerprint_flag,
      fingerprint_value,
      onboarding_flag,
      onboarding_value,
    };
    const naim::hostd::HostdCommandLine command_line(12, argv);
    const auto request =
      support.ResolveAssignmentRequest(command_line, node_config, "beta");
    Expect(request.common.node_name == "beta", "assignment node name should be preserved");
    Expect(
      request.controller_url.has_value() &&
        *request.controller_url == "http://127.0.0.1:28081",
      "controller url should be preserved");
    Expect(
      request.host_private_key_path.has_value() &&
        *request.host_private_key_path == "/tmp/hostd.key",
      "host private key should be preserved");
    Expect(
      request.controller_fingerprint.has_value() &&
        *request.controller_fingerprint == "sha256:abc",
      "controller fingerprint should be preserved");
    Expect(
      request.onboarding_key.has_value() && *request.onboarding_key == "token",
      "onboarding key should be preserved");
    Expect(
      request.hostd_compose_file.has_value() &&
        *request.hostd_compose_file == "/srv/naim/hostd/docker-compose.yml",
      "hostd compose file should come from config");
    Expect(
      request.compose_mode == naim::hostd::ComposeMode::Exec,
      "assignment compose mode should use config when no explicit compose mode is provided");
    std::cout << "ok: hostd-cli-request-resolution-assignment\n";
  }

  {
    char command[] = "show-state-ops";
    char* argv[] = {
      command,
      command,
    };
    const naim::hostd::HostdCommandLine command_line(2, argv);
    const auto request =
      support.ResolveStateOpsRequest(command_line, node_config, "configured-node");
    Expect(request.common.node_name == "configured-node", "configured node should be preserved");
    Expect(request.common.storage_root == "/srv/naim", "configured storage root should be used");
    Expect(
      request.common.runtime_root.has_value() &&
        *request.common.runtime_root == "/srv/naim/runtime",
      "configured runtime root should be used");
    Expect(request.common.state_root == "/srv/naim/state", "configured state root should be used");
    Expect(request.db_path == "/srv/naim/controller.sqlite", "configured db should be used");
    Expect(request.artifacts_root == "/srv/naim/artifacts", "configured artifacts should be used");
    Expect(
      request.compose_mode == naim::hostd::ComposeMode::Exec,
      "configured compose mode should be used");
    std::cout << "ok: hostd-cli-request-resolution-config-defaults\n";
  }

  {
    char command[] = "apply-next-assignment";
    char* argv[] = {
      command,
      command,
    };
    const naim::hostd::HostdCommandLine command_line(2, argv);
    const auto request =
      support.ResolveAssignmentRequest(command_line, node_config, "configured-node");
    Expect(
      request.controller_url.has_value() &&
        *request.controller_url == "http://controller.internal:18080",
      "configured controller url should be used");
    Expect(
      request.host_private_key_path.has_value() &&
        *request.host_private_key_path == "/srv/naim/keys/hostd.key.b64",
      "configured host private key should be used");
    Expect(
      request.controller_fingerprint.has_value() &&
        *request.controller_fingerprint == "sha256:configured",
      "configured controller fingerprint should be used");
    Expect(
      request.onboarding_key.has_value() &&
        *request.onboarding_key == "configured-token",
      "configured onboarding key should be used");
    Expect(
      request.hostd_compose_file.has_value() &&
        *request.hostd_compose_file == "/srv/naim/hostd/docker-compose.yml",
      "configured hostd compose file should be used");
    Expect(
      request.compose_mode == naim::hostd::ComposeMode::Exec,
      "configured assignment compose mode should be used");
    std::cout << "ok: hostd-cli-request-resolution-assignment-config-defaults\n";
  }

  {
    char command[] = "report-observed-state";
    char node_flag[] = "--node";
    char node_value[] = "delta";
    char storage_flag[] = "--storage-root";
    char storage_value[] = "/tmp/naim-storage-override";
    char* argv[] = {
      command,
      command,
      node_flag,
      node_value,
      storage_flag,
      storage_value,
    };
    const naim::hostd::HostdCommandLine command_line(6, argv);
    const auto request =
      support.ResolveAssignmentRequest(command_line, node_config, "delta");
    Expect(
      request.common.storage_root == "/tmp/naim-storage-override",
      "explicit storage root should override node config");
    std::cout << "ok: hostd-cli-request-resolution-storage-root-override\n";
  }

  {
    namespace fs = std::filesystem;
    const auto secret_path =
        fs::temp_directory_path() / "naim-hostd-cli-onboarding-key-test";
    {
      std::ofstream output(secret_path);
      output << "file-token\n";
    }
    char command[] = "apply-next-assignment";
    char onboarding_flag[] = "--onboarding-key-file";
    auto secret_path_text = secret_path.string();
    char* argv[] = {
      command,
      command,
      onboarding_flag,
      secret_path_text.data(),
    };
    const naim::hostd::HostdCommandLine command_line(4, argv);
    const auto request = support.ResolveAssignmentRequest(
        command_line, node_config, "file-configured-node");
    Expect(request.onboarding_key.has_value() &&
               *request.onboarding_key == "file-token" &&
               request.onboarding_key_file.has_value() &&
               *request.onboarding_key_file == secret_path.string(),
           "onboarding key file should be resolved without exposing the secret "
           "in argv");
    std::error_code cleanup_error;
    fs::remove(secret_path, cleanup_error);
    std::cout << "ok: hostd-cli-request-resolution-onboarding-key-file\n";
  }

  return 0;

}
