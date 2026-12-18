#pragma once

#include "naim/runtime/command_line.h"
#include <optional>
#include <ostream>
#include <string>

namespace naim::controller {

class ControllerCommandLine : public CommandLine {
 public:
  ControllerCommandLine(int argc, char** argv);

  void PrintUsage(std::ostream& output) const override;

  std::optional<std::string> node() const;
  std::optional<std::string> db() const;
  std::optional<std::string> bundle() const;
  std::optional<std::string> plane() const;
  std::optional<std::string> artifacts_root() const;
  std::optional<std::string> listen_host() const;
  std::optional<std::string> internal_listen_host() const;
  std::optional<int> listen_port() const;
  std::optional<std::string> ui_root() const;
  std::optional<std::string> web_ui_root() const;
  std::optional<std::string> controller_upstream() const;
  std::optional<std::string> skills_factory_upstream() const;
  std::optional<std::string> compose_mode() const;
  std::optional<std::string> controller() const;
  std::optional<int> id() const;
  std::optional<int> stale_after() const;
  std::optional<int> limit() const;
  std::optional<std::string> availability() const;
  std::optional<std::string> message() const;
  std::optional<std::string> status() const;
  std::optional<std::string> worker() const;
  std::optional<std::string> category() const;
  std::optional<std::string> public_key() const;
  std::optional<std::string> public_key_base64() const;
  std::optional<std::string> state_file() const;
  std::optional<std::string> manifest() const;
  std::optional<std::string> fingerprint() const;
  std::optional<std::string> name() const;
  std::optional<std::string> scopes() const;
  std::optional<std::string> expires_at() const;
  std::optional<std::string> plan_fingerprint() const;
  std::optional<std::string> node_public_key_file() const;
  std::optional<std::string> accounts_file() const;
  std::optional<std::string> output_file() const;
  std::optional<std::string> secret_file() const;
  std::optional<std::string> service_account() const;
  // Accepts only a complete whole number of 1 or more.
  std::optional<int> expected_sessions() const;
  std::optional<int> expires_in() const;
  bool ensure() const;
  bool managed_rollout() const;

};

}  // namespace naim::controller
