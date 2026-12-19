#include "naim/controller/app/remote_controller_cli_service.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <utility>

#include "naim/client/client.h"
#include "naim/client/client_credentials.h"

namespace naim::controller {

RemoteControllerCliService::RemoteControllerCliService(std::string address)
    : address_(std::move(address)) {}

std::optional<std::string> RemoteControllerCliService::FindAddress(
    const ControllerCommandLine& cli) {
  if (cli.db()) {
    return std::nullopt;
  }
  auto address = cli.controller();
  if (!address) {
    const char* variable = std::getenv("NAIM_CONTROLLER");
    address = variable != nullptr && *variable != '\0' ? variable : ReadAddressFile();
  }
  if (address) {
    const auto first = address->find_first_not_of(" \t\r\n");
    const auto last = address->find_last_not_of(" \t\r\n");
    *address = first == std::string::npos ? "" : address->substr(first, last - first + 1);
  }
  return address;
}

std::optional<std::string> RemoteControllerCliService::ReadAddressFile() {
  const char* folder = std::getenv("XDG_CONFIG_HOME");
  std::filesystem::path path;
  if (folder != nullptr && *folder != '\0') {
    path = std::filesystem::path(folder);
  } else if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    path = std::filesystem::path(home) / ".config";
  } else {
    return std::nullopt;
  }
  path = path / "naim" / "controller";
  // Throws if the folder cannot be read. The command must not use the local
  // database then.
  if (!std::filesystem::exists(path)) {
    return std::nullopt;
  }
  std::ifstream file(path);
  std::ostringstream text;
  text << file.rdbuf();
  if (text.str().find_first_not_of(" \t\r\n") == std::string::npos) {
    return std::nullopt;
  }
  return text.str();
}

int RemoteControllerCliService::ExecuteCommand(const std::string& name,
                                               const ControllerCommandLine& cli) const {
  auto options = Options(cli);
  const auto command = Commands().find(name);
  if (command == Commands().end()) {
    std::cerr << "error: command '" << name << "' is not available through --controller yet\n";
    return 1;
  }
  if (const auto error = FindWrongOption(name, command->second, options); !error.empty()) {
    std::cerr << "error: " << error << "\n";
    return 1;
  }
  if (command->second.operation == "nodes.rotate-key") {
    // The option can name a file or a pipe, so it is read only here and once.
    options["public-key"] = cli.public_key_base64().value_or("");
  }
  const client::Client client(address_, client::ClientCredentials::FromEnvironment(),
                              {.connect_timeout = std::chrono::seconds{3}});
  return Print(command->second, client.Call(Request(command->second, options)));
}

const std::map<std::string, RemoteCommand>& RemoteControllerCliService::Commands() {
  using enum RemoteCommand::Output;
  static const std::map<std::string, RemoteCommand> commands{
      {"list-planes", {.operation = "planes.list", .output = kWithStatus}},
      {"show-plane",
       {.operation = "planes.get",
        .output = kWithStatus,
        .id_option = "plane",
        .required = {"plane"}}},
      {"start-plane",
       {.operation = "planes.start",
        .output = kAction,
        .id_option = "plane",
        .required = {"plane"}}},
      {"stop-plane",
       {.operation = "planes.stop",
        .output = kAction,
        .id_option = "plane",
        .required = {"plane"}}},
      {"delete-plane",
       {.operation = "planes.delete",
        .output = kAction,
        .id_option = "plane",
        .required = {"plane"}}},
      {"show-state", {.operation = "planes.state"}},
      {"show-hostd-hosts", {.operation = "system.nodes", .query = {{"node", "node"}}}},
      {"revoke-hostd",
       {.operation = "nodes.revoke",
        .output = kAction,
        .id_option = "node",
        .body = {{"message", "message"}},
        .required = {"node"}}},
      {"rotate-hostd-key",
       {.operation = "nodes.rotate-key",
        .output = kAction,
        .id_option = "node",
        .body = {{"public_key_base64", "public-key"}, {"message", "message"}},
        .required = {"node", "public-key"}}},
      {"reset-hostd-onboarding",
       {.operation = "nodes.reset-onboarding",
        .id_option = "node",
        .body = {{"message", "message"}},
        .required = {"node"}}},
      {"set-hostd-storage-role",
       {.operation = "nodes.storage-role",
        .id_option = "node",
        .body = {{"enabled", "status"}, {"message", "message"}},
        .required = {"node", "status"}}},
      {"show-host-assignments", {.operation = "nodes.assignments", .query = {{"node", "node"}}}},
      {"show-host-observations",
       {.operation = "nodes.observations",
        .query = {{"plane", "plane"}, {"node", "node"}, {"stale_after", "stale-after"}}}},
      {"show-host-health",
       {.operation = "nodes.health",
        .query = {{"node", "node"}, {"stale_after", "stale-after"}}}},
      {"show-telemetry-health",
       {.operation = "system.telemetry.health", .query = {{"plane", "plane"}}}},
      {"show-disk-state",
       {.operation = "nodes.disks", .query = {{"node", "node"}, {"plane", "plane"}}}},
      {"show-rollout-actions",
       {.operation = "scheduler.actions", .query = {{"node", "node"}, {"plane", "plane"}}}},
      {"show-rebalance-plan",
       {.operation = "scheduler.plan",
        .query = {{"node", "node"}, {"plane", "plane"}, {"stale_after", "stale-after"}}}},
      {"show-events",
       {.operation = "events.list",
        .query = {{"plane", "plane"},
                  {"node", "node"},
                  {"worker", "worker"},
                  {"category", "category"},
                  {"limit", "limit"}}}},
      {"show-node-availability",
       {.operation = "nodes.availability.list", .query = {{"node", "node"}}}},
      {"validate-bundle",
       {.operation = "bundles.validate",
        .output = kAction,
        .query = {{"bundle", "bundle"}},
        .required = {"bundle"}}},
      {"preview-bundle",
       {.operation = "bundles.preview",
        .output = kAction,
        .query = {{"bundle", "bundle"}, {"node", "node"}},
        .required = {"bundle"}}},
      {"import-bundle",
       {.operation = "bundles.import",
        .output = kAction,
        .query = {{"bundle", "bundle"}},
        .required = {"bundle"}}},
      {"apply-bundle",
       {.operation = "bundles.apply",
        .output = kAction,
        .query = {{"bundle", "bundle"}, {"artifacts_root", "artifacts-root"}},
        .required = {"bundle"}}},
      {"scheduler-tick",
       {.operation = "scheduler.tick",
        .output = kAction,
        .query = {{"artifacts_root", "artifacts-root"}}}},
      {"reconcile-rebalance-proposals",
       {.operation = "scheduler.proposals.reconcile",
        .output = kAction,
        .query = {{"artifacts_root", "artifacts-root"}}}},
      {"reconcile-rollout-actions",
       {.operation = "scheduler.actions.reconcile",
        .output = kAction,
        .query = {{"artifacts_root", "artifacts-root"}}}},
      {"apply-rebalance-proposal",
       {.operation = "scheduler.proposals.apply",
        .output = kAction,
        .query = {{"worker", "worker"}, {"artifacts_root", "artifacts-root"}},
        .required = {"worker"}}},
      {"set-rollout-action-status",
       {.operation = "scheduler.actions.set-status",
        .output = kAction,
        .query = {{"id", "id"}, {"status", "status"}, {"message", "message"}},
        .required = {"id", "status"}}},
      {"enqueue-rollout-eviction",
       {.operation = "scheduler.actions.evict",
        .output = kAction,
        .query = {{"id", "id"}},
        .required = {"id"}}},
      {"apply-ready-rollout-action",
       {.operation = "scheduler.actions.apply",
        .output = kAction,
        .query = {{"id", "id"}, {"artifacts_root", "artifacts-root"}},
        .required = {"id"}}},
      {"set-node-availability",
       {.operation = "nodes.availability.set",
        .output = kAction,
        .query = {{"node", "node"}, {"availability", "availability"}, {"message", "message"}},
        .required = {"node", "availability"}}},
      {"retry-host-assignment",
       {.operation = "nodes.assignments.retry",
        .output = kAction,
        .query = {{"id", "id"}},
        .required = {"id"}}},
  };
  return commands;
}

std::map<std::string, std::string> RemoteControllerCliService::Options(
    const ControllerCommandLine& cli) {
  std::map<std::string, std::string> options;
  // The numbers come first. A wrong one is an error for each command.
  for (const auto& [option, number] : {std::pair{"stale-after", cli.stale_after()},
                                       std::pair{"id", cli.id()},
                                       std::pair{"limit", cli.limit()}}) {
    if (number) {
      options.emplace(option, std::to_string(*number));
    }
  }
  for (const auto& [option, value] : {std::pair{"artifacts-root", cli.artifacts_root()},
                                      std::pair{"availability", cli.availability()},
                                      std::pair{"bundle", cli.bundle()},
                                      std::pair{"category", cli.category()},
                                      std::pair{"message", cli.message()},
                                      std::pair{"node", cli.node()},
                                      std::pair{"plane", cli.plane()},
                                      std::pair{"public-key", cli.public_key()},
                                      std::pair{"status", cli.status()},
                                      std::pair{"worker", cli.worker()}}) {
    if (value) {
      options.emplace(option, *value);
    }
  }
  return options;
}

std::string RemoteControllerCliService::FindWrongOption(
    const std::string& name, const RemoteCommand& command,
    const std::map<std::string, std::string>& options) {
  for (const auto& option : command.required) {
    if (!options.contains(option)) {
      return option == "plane" ? "missing required --plane for remote " + name
                               : "--" + option + " is required";
    }
  }
  if (command.operation == "nodes.storage-role" && options.at("status") != "enabled" &&
      options.at("status") != "disabled") {
    return "--status must be enabled or disabled";
  }
  return {};
}

client::ClientRequest RemoteControllerCliService::Request(
    const RemoteCommand& command, const std::map<std::string, std::string>& options) {
  client::ClientRequest request{.operation = command.operation};
  if (!command.id_option.empty()) {
    request.arguments["id"] = options.at(command.id_option);
  }
  for (const auto& [field, option] : command.query) {
    const auto found = options.find(option);
    request.query.emplace_back(field, found == options.end() ? std::string{} : found->second);
  }
  for (const auto& [field, option] : command.body) {
    const auto found = options.find(option);
    if (found == options.end()) {
      continue;
    }
    if (!request.body) {
      request.body = nlohmann::json::object();
    }
    // The storage role is a status for the command and true or false in the API.
    if (field == "enabled") {
      (*request.body)[field] = found->second == "enabled";
    } else {
      (*request.body)[field] = found->second;
    }
  }
  return request;
}

int RemoteControllerCliService::Print(const RemoteCommand& command,
                                      const client::ClientResponse& response) {
  auto answer = response.Json();
  if (answer.is_null()) {
    answer = nlohmann::json::object();
  }
  if (command.output == RemoteCommand::Output::kWithStatus) {
    if (answer.is_object()) {
      answer["_http_status"] = response.status;
    }
    std::cout << answer.dump(2) << "\n";
    return 0;
  }
  if (response.status >= 400) {
    std::cerr << answer.dump(2) << "\n";
    return 1;
  }
  const bool action = command.output == RemoteCommand::Output::kAction && answer.is_object();
  const auto output = action ? answer.value("output", std::string{}) : std::string{};
  if (output.empty()) {
    std::cout << answer.dump(2) << "\n";
  } else {
    std::cout << output << (output.ends_with('\n') ? "" : "\n");
  }
  return action ? answer.value("exit_code", 0) : 0;
}

}  // namespace naim::controller
