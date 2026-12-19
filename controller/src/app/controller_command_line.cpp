#include "naim/controller/app/controller_command_line.h"

#include <cctype>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace naim::controller {

ControllerCommandLine::ControllerCommandLine(int argc, char **argv):
  CommandLine(argc, argv) {}

void ControllerCommandLine::PrintUsage(std::ostream& output) const {
  output
      << "Usage:\n"
      << "  naim-controller show-demo-plan\n"
      << "  naim-controller render-demo-compose [--node <node-name>]\n"
      << "  naim-controller init-db [--db <path>]\n"
      << "  naim-controller issue-registration-invite --name <admin-user> "
         "--output <file> [--expires-in <300..3600>] [--db <path>]\n"
      << "  naim-controller grant-training-operator --name <user> [--db "
         "<path>]\n"
      << "  naim-controller revoke-training-operator --name <user> [--db "
         "<path>]\n"
      << "  naim-controller register-training-executor --manifest <file> [--db "
         "<path>]\n"
      << "  naim-controller training-controller-identity [--db <path>]\n"
      << "  naim-controller list-training-controllers [--db <path>]\n"
      << "  naim-controller approve-training-controller --manifest <file> --name <admin-user> [--db <path>]\n"
      << "  naim-controller revoke-training-controller --fingerprint <sha256> --name <admin-user> [--db <path>]\n"
      << "  naim-controller check-training-controller --fingerprint <sha256> [--db <path>]\n"
      << "  naim-controller access-key issue --name <name> --scopes "
         "<comma-list> --secret-file <path> [--plane <name>] [--expires-at "
         "<UTC SQL timestamp>] [--ensure] [--db <path>]\n"
      << "  naim-controller access-key list [--db <path>]\n"
      << "  naim-controller access-key revoke --name <name> [--db <path>]\n"
      << "  naim-controller service-conversations show --plane <plane-name> "
         "--service-account <account-id> [--db <path>]\n"
      << "  naim-controller service-conversations delete --plane <plane-name> "
         "--service-account <account-id> --expected-sessions <count> "
         "[--db <path>]\n"
      << "  naim-controller issue-installation-grant --plan-fingerprint "
         "<sha256> --node-public-key <pem-file> --accounts <json-file> "
         "--output <json-file> [--expires-in <300..3600>] [--db <path>]\n"
      << "  naim-controller seed-demo [--db <path>]\n"
      << "  naim-controller validate-bundle --bundle <dir>\n"
      << "  naim-controller preview-bundle --bundle <dir> [--node <node-name>]\n"
      << "  naim-controller plan-bundle --bundle <dir> [--db <path>]\n"
      << "  naim-controller plan-host-ops --bundle <dir> [--db <path>] [--artifacts-root <path>] [--node <node-name>]\n"
      << "  naim-controller apply-state-file --state <path> [--db <path>] [--artifacts-root <path>] [--managed-rollout]\n"
      << "  naim-controller apply-bundle --bundle <dir> [--db <path>] [--artifacts-root <path>]\n"
      << "  naim-controller import-bundle --bundle <dir> [--db <path>]\n"
      << "  naim-controller show-host-assignments [--db <path>] [--node <node-name>]\n"
      << "  naim-controller show-host-observations [--db <path>] [--plane <plane-name>] [--node <node-name>] [--stale-after <seconds>]\n"
      << "  naim-controller show-host-health [--db <path>] [--node <node-name>] [--stale-after <seconds>]\n"
      << "  naim-controller show-telemetry-health [--db <path>] [--plane <plane-name>]\n"
      << "  naim-controller show-disk-state [--db <path>] [--plane <plane-name>] [--node <node-name>]\n"
      << "  naim-controller show-rollout-actions [--db <path>] [--plane <plane-name>] [--node <node-name>]\n"
      << "  naim-controller show-rebalance-plan [--db <path>] [--plane <plane-name>] [--node <node-name>]\n"
      << "  naim-controller show-events [--db <path>] [--plane <plane-name>] [--node <node-name>] [--worker <worker-name>] [--category <category>] [--limit <count>]\n"
      << "  naim-controller apply-rebalance-proposal --worker <worker-name> [--db <path>] [--artifacts-root <path>]\n"
      << "  naim-controller reconcile-rebalance-proposals [--db <path>] [--artifacts-root <path>]\n"
      << "  naim-controller scheduler-tick [--db <path>] [--artifacts-root <path>]\n"
      << "  naim-controller set-rollout-action-status --id <action-id> --status <pending|acknowledged|ready-to-retry> [--message <text>] [--db <path>]\n"
      << "  naim-controller enqueue-rollout-eviction --id <action-id> [--db <path>]\n"
      << "  naim-controller reconcile-rollout-actions [--db <path>] [--artifacts-root <path>]\n"
      << "  naim-controller apply-ready-rollout-action --id <action-id> [--db <path>] [--artifacts-root <path>]\n"
      << "  naim-controller show-node-availability [--db <path>] [--node <node-name>]\n"
      << "  naim-controller set-node-availability --node <node-name> --availability <active|draining|unavailable> [--message <text>] [--db <path>]\n"
      << "  naim-controller retry-host-assignment --id <assignment-id> [--db <path>]\n"
      << "  naim-controller list-planes [--db <path>]\n"
      << "  naim-controller show-plane --plane <plane-name> [--db <path>]\n"
      << "  naim-controller start-plane --plane <plane-name> [--db <path>]\n"
      << "  naim-controller stop-plane --plane <plane-name> [--db <path>]\n"
      << "  naim-controller delete-plane --plane <plane-name> [--db <path>]\n"
      << "  naim-controller show-hostd-hosts [--db <path>] [--node <node-name>]\n"
      << "  naim-controller provision-hostd --node <node-name> [--db <path>]\n"
      << "  naim-controller revoke-hostd --node <node-name> [--db <path>] [--message <text>]\n"
      << "  naim-controller rotate-hostd-key --node <node-name> --public-key <base64-or-file> [--db <path>] [--message <text>]\n"
      << "  naim-controller reset-hostd-onboarding --node <node-name> [--db <path>] [--message <text>]\n"
      << "  naim-controller set-hostd-storage-role --node <node-name> --status <enabled|disabled> [--db <path>] [--message <text>]\n"
      << "  naim-controller rollout-release --manifest <path> [--db <path>] [--message <text>]\n"
      << "  naim-controller ensure-web-ui [--db <path>] [--web-ui-root <path>] [--listen-port <port>] [--controller-upstream <url>] [--compose-mode skip|exec]\n"
      << "  naim-controller show-web-ui-status [--db <path>] [--web-ui-root <path>]\n"
      << "  naim-controller stop-web-ui [--db <path>] [--web-ui-root <path>] [--compose-mode skip|exec]\n"
      << "  naim-controller show-state [--db <path>]\n"
      << "  naim-controller render-infer-runtime [--db <path>]\n"
      << "  naim-controller render-compose [--db <path>] [--node <node-name>]\n"
      << "  naim-controller serve [--db <path>] [--listen-host <host>] --internal-listen-host <host> [--listen-port <port>] [--ui-root <path>] [--skills-factory-upstream <http://host:port>]\n"
      << "  naim-controller serve-skills-factory [--db <path>] [--artifacts-root <path>] [--listen-host <host>] [--listen-port <port>]\n"
      << "\n"
      << "Remote operator CLI:\n"
      << "  most inspection and mutation commands also accept --controller <http(s)://host[:port]>\n"
      << "  target resolution order: --controller, NAIM_CONTROLLER, ~/.config/naim/controller\n"
      << "  auth token order: NAIM_CONTROLLER_SESSION_TOKEN, NAIM_CONTROLLER_TOKEN, NAIM_CONTROLLER_BEARER_TOKEN, NAIM_CONTROLLER_COOKIE\n"
      << "  explicit --db keeps the command local\n";
}

std::optional<std::string> ControllerCommandLine::node() const {
  return FindOptionValue("--node");
}

std::optional<std::string> ControllerCommandLine::db() const {
  return FindOptionValue("--db");
}

std::optional<std::string> ControllerCommandLine::bundle() const {
  return FindOptionValue("--bundle");
}

std::optional<std::string> ControllerCommandLine::plane() const {
  return FindOptionValue("--plane");
}

std::optional<std::string> ControllerCommandLine::artifacts_root() const {
  return FindOptionValue("--artifacts-root");
}

std::optional<std::string> ControllerCommandLine::listen_host() const {
  return FindOptionValue("--listen-host");
}

std::optional<std::string> ControllerCommandLine::internal_listen_host() const {
  return FindOptionValue("--internal-listen-host");
}

std::optional<int> ControllerCommandLine::listen_port() const {
  return FindIntOption("--listen-port");
}

std::optional<std::string> ControllerCommandLine::ui_root() const {
  return FindOptionValue("--ui-root");
}

std::optional<std::string> ControllerCommandLine::web_ui_root() const {
  return FindOptionValue("--web-ui-root");
}

std::optional<std::string> ControllerCommandLine::controller_upstream() const {
  return FindOptionValue("--controller-upstream");
}

std::optional<std::string>
ControllerCommandLine::skills_factory_upstream() const {
  return FindOptionValue("--skills-factory-upstream");
}

std::optional<std::string> ControllerCommandLine::compose_mode() const {
  return FindOptionValue("--compose-mode");
}

std::optional<std::string> ControllerCommandLine::controller() const {
  return FindOptionValue("--controller");
}

std::optional<int> ControllerCommandLine::id() const {
  return FindIntOption("--id");
}

std::optional<int> ControllerCommandLine::stale_after() const {
  return FindIntOption("--stale-after");
}

std::optional<int> ControllerCommandLine::limit() const {
  return FindIntOption("--limit");
}

std::optional<std::string> ControllerCommandLine::availability() const {
  return FindOptionValue("--availability");
}

std::optional<std::string> ControllerCommandLine::message() const {
  return FindOptionValue("--message");
}

std::optional<std::string> ControllerCommandLine::status() const {
  return FindOptionValue("--status");
}

std::optional<std::string> ControllerCommandLine::worker() const {
  return FindOptionValue("--worker");
}

std::optional<std::string> ControllerCommandLine::category() const {
  return FindOptionValue("--category");
}

std::optional<std::string> ControllerCommandLine::public_key() const {
  return FindOptionValue("--public-key");
}

std::optional<std::string> ControllerCommandLine::public_key_base64() const {
  const auto value = public_key();
  if (!value.has_value()) {
    return std::nullopt;
  }
  const std::filesystem::path candidate(*value);
  if (std::filesystem::exists(candidate)) {
    return Trim(ReadTextFile(candidate.string()));
  }
  return value;
}

std::optional<std::string> ControllerCommandLine::state_file() const {
  return FindOptionValue("--state");
}

std::optional<std::string> ControllerCommandLine::manifest() const {
  return FindOptionValue("--manifest");
}

std::optional<std::string> ControllerCommandLine::name() const {
  return FindOptionValue("--name");
}

std::optional<std::string> ControllerCommandLine::scopes() const {
  return FindOptionValue("--scopes");
}

std::optional<std::string> ControllerCommandLine::expires_at() const {
  return FindOptionValue("--expires-at");
}

std::optional<std::string> ControllerCommandLine::plan_fingerprint() const {
  return FindOptionValue("--plan-fingerprint");
}

std::optional<std::string> ControllerCommandLine::fingerprint() const {
  return FindOptionValue("--fingerprint");
}

std::optional<std::string> ControllerCommandLine::node_public_key_file() const {
  return FindOptionValue("--node-public-key");
}

std::optional<std::string> ControllerCommandLine::accounts_file() const {
  return FindOptionValue("--accounts");
}

std::optional<std::string> ControllerCommandLine::output_file() const {
  return FindOptionValue("--output");
}

std::optional<std::string> ControllerCommandLine::secret_file() const {
  return FindOptionValue("--secret-file");
}

std::optional<std::string> ControllerCommandLine::service_account() const {
  return FindOptionValue("--service-account");
}

std::optional<int> ControllerCommandLine::expected_sessions() const {
  // FindIntOption accepts "26abc" as 26. A permanent removal must not.
  const auto value = FindOptionValue("--expected-sessions").value_or("");
  const char* const end = value.data() + value.size();
  int count = 0;
  const auto result = std::from_chars(value.data(), end, count);
  return result.ec == std::errc{} && result.ptr == end && count > 0
             ? std::optional(count)
             : std::nullopt;
}

std::optional<int> ControllerCommandLine::expires_in() const {
  return FindIntOption("--expires-in");
}

bool ControllerCommandLine::ensure() const { return HasFlag("--ensure"); }

bool ControllerCommandLine::managed_rollout() const {
  return HasFlag("--managed-rollout");
}

}  // namespace naim::controller
