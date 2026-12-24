#include "naim/host/app/hostd_self_update_support.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace naim::hostd {

namespace {

std::string PathString(const std::filesystem::path& path) {
  return path.lexically_normal().string();
}

}  // namespace

bool HostdSelfUpdateSupport::IsPathWithin(
    const std::filesystem::path& child,
    const std::filesystem::path& parent) {
  const auto normalized_child = child.lexically_normal();
  const auto normalized_parent = parent.lexically_normal();
  auto child_it = normalized_child.begin();
  auto parent_it = normalized_parent.begin();
  for (; parent_it != normalized_parent.end(); ++parent_it, ++child_it) {
    if (child_it == normalized_child.end() || *child_it != *parent_it) {
      return false;
    }
  }
  return true;
}

std::string HostdSelfUpdateSupport::SanitizeContainerNamePart(
    const std::string& value) {
  std::string sanitized;
  sanitized.reserve(value.size());
  for (const char ch : value) {
    const unsigned char uch = static_cast<unsigned char>(ch);
    if (std::isalnum(uch) != 0 || ch == '_' || ch == '.' || ch == '-') {
      sanitized.push_back(static_cast<char>(std::tolower(uch)));
    } else {
      sanitized.push_back('-');
    }
  }
  while (!sanitized.empty() && sanitized.front() == '-') {
    sanitized.erase(sanitized.begin());
  }
  while (!sanitized.empty() && sanitized.back() == '-') {
    sanitized.pop_back();
  }
  if (sanitized.empty()) {
    return "unknown";
  }
  return sanitized;
}

std::string HostdSelfUpdateSupport::BuildHelperContainerName(
    const std::string& node_name,
    const std::string& release_tag) {
  std::string name = "naim-hostd-self-update-" +
                     SanitizeContainerNamePart(node_name) + "-" +
                     SanitizeContainerNamePart(release_tag);
  constexpr std::size_t kMaxNameLength = 96;
  if (name.size() > kMaxNameLength) {
    name.resize(kMaxNameLength);
    while (!name.empty() && name.back() == '-') {
      name.pop_back();
    }
  }
  return name.empty() ? "naim-hostd-self-update" : name;
}

std::string HostdSelfUpdateSupport::ImageLineExpression(const std::string& program) {
  return "^([[:space:]]*image:[[:space:]]*)([^[:space:]]+/)?" + program +
         "(-[a-z]+)?(:[^[:space:]]+|@sha256:[a-f0-9]+)?[[:space:]]*$";
}

bool HostdSelfUpdateSupport::HasImage(const std::filesystem::path& compose_file,
                                      const std::string& program) {
  const std::regex expression(ImageLineExpression(program), std::regex::extended);
  std::ifstream input(compose_file);
  for (std::string line; std::getline(input, line);) {
    if (std::regex_match(line, expression)) {
      return true;
    }
  }
  return false;
}

std::string HostdSelfUpdateSupport::PullUpdateImage(
    const HostdSelfUpdateRequest& request, const std::string& docker) const {
  // The local installation selects the registry and project. A rollout can
  // select a backend and version within that project, but cannot move it.
  std::ifstream compose(request.compose_file);
  const std::regex current(ImageLineExpression(request.program), std::regex::extended);
  std::string prefix;
  for (std::string line; std::getline(compose, line);) {
    std::smatch match;
    if (!std::regex_match(line, match, current)) continue;
    if (!prefix.empty() || !match[2].matched) {
      throw std::runtime_error("hostd-self-update: expected one explicit registry image");
    }
    prefix = match[2].str();
  }
  const auto registry = prefix.substr(0, prefix.find('/'));
  if (compose.bad() || prefix.empty() || !request.image.starts_with(prefix) ||
      (registry != "localhost" && registry.find_first_of(".:") == std::string::npos) ||
      prefix.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-_:/") != std::string::npos ||
      !std::isalnum(static_cast<unsigned char>(registry.front()))) {
    throw std::runtime_error("hostd-self-update: use the installed registry and project");
  }
  const std::regex version(request.program +
      "(-[a-z]+)?(:[a-zA-Z0-9_][a-zA-Z0-9_.-]{0,127}|@sha256:[a-f0-9]{64})");
  if (!std::regex_match(request.image.substr(prefix.size()), version)) {
    throw std::runtime_error("hostd-self-update: invalid program image or version");
  }

  // Never authorize a privileged launch from a local tag or a peer's claim.
  std::string command = docker;
  if (request.registry_config_available) {
    command += " --config " + command_support_.ShellQuote(PathString(request.registry_config_dir));
  }
  int status = -1;
  std::istringstream output(command_support_.RunCommandCapture(
      command + " pull " + command_support_.ShellQuote(request.image), &status));
  if (status != 0) throw std::runtime_error("hostd-self-update: registry pull failed");

  std::string digest;
  const std::regex valid_digest("sha256:[a-f0-9]{64}");
  for (std::string line; std::getline(output, line);) {
    if (!line.starts_with("Digest:")) continue;
    const auto value = command_support_.Trim(line.substr(7));
    if (!std::regex_match(value, valid_digest) || (!digest.empty() && digest != value)) {
      throw std::runtime_error("hostd-self-update: invalid registry digest");
    }
    digest = value;
  }
  const auto separator = request.image.find_first_of(":@", prefix.size());
  if (digest.empty() || (request.image[separator] == '@' &&
                         request.image.substr(separator + 1) != digest)) {
    throw std::runtime_error("hostd-self-update: missing or mismatched registry digest");
  }
  return request.image.substr(0, separator) + "@" + digest;
}

HostdSelfUpdatePlan HostdSelfUpdateSupport::BuildPlan(
    const HostdSelfUpdateRequest& request) const {
  const std::string sed_expression =
      "s#" + ImageLineExpression(request.program) + "#\\1" + request.image + "#";

  std::string script = "#!/usr/bin/env bash\n"
                       "set -euo pipefail\n";
  if (request.registry_config_available) {
    script += "export DOCKER_CONFIG=" +
              command_support_.ShellQuote(PathString(request.registry_config_dir)) + "\n";
  }
  script += "sed -i -E " + command_support_.ShellQuote(sed_expression) + " " +
            command_support_.ShellQuote(PathString(request.compose_file)) + "\n"
            "grep -F " + command_support_.ShellQuote("image: " + request.image) +
            " " + command_support_.ShellQuote(PathString(request.compose_file)) +
            " >/dev/null\n"
            "sleep 2\n"
            "docker image inspect " + command_support_.ShellQuote(request.image) +
            " >/dev/null 2>&1 || docker compose -f " +
            command_support_.ShellQuote(PathString(request.compose_file)) +
            " pull naim-hostd\n"
            "docker compose -f " + command_support_.ShellQuote(PathString(request.compose_file)) +
            " up -d --remove-orphans --force-recreate naim-hostd\n";

  const std::string helper_container_name =
      BuildHelperContainerName(request.node_name, request.release_tag);

  std::vector<std::string> mounts{
      "/var/run/docker.sock:/var/run/docker.sock",
      PathString(request.hostd_root) + ":" + PathString(request.hostd_root),
  };
  const std::filesystem::path compose_parent = request.compose_file.parent_path();
  if (!compose_parent.empty() && !IsPathWithin(compose_parent, request.hostd_root)) {
    mounts.push_back(PathString(compose_parent) + ":" + PathString(compose_parent));
  }
  if (request.registry_config_available &&
      !IsPathWithin(request.registry_config_dir, request.hostd_root)) {
    mounts.push_back(PathString(request.registry_config_dir) + ":" +
                     PathString(request.registry_config_dir) + ":ro");
  }

  std::string launch_command = command_support_.ResolvedDockerCommand();
  if (request.registry_config_available) {
    launch_command += " --config " +
                      command_support_.ShellQuote(PathString(request.registry_config_dir));
  }
  launch_command += " run --rm --detach --privileged --name " +
                    command_support_.ShellQuote(helper_container_name) +
                    " --user 0:0";
  if (!request.docker_socket_group_id.empty()) {
    launch_command += " --group-add " +
                      command_support_.ShellQuote(request.docker_socket_group_id);
  }
  launch_command += " --entrypoint " + command_support_.ShellQuote("/usr/bin/env");
  for (const std::string& mount : mounts) {
    launch_command += " -v " + command_support_.ShellQuote(mount);
  }
  launch_command += " " + command_support_.ShellQuote(request.image) +
                    " bash -lc " +
                    command_support_.ShellQuote(
                        "bash " + command_support_.ShellQuote(PathString(request.update_script)) +
                        " >>" + command_support_.ShellQuote(PathString(request.update_log)) +
                        " 2>&1");

  return HostdSelfUpdatePlan{
      script,
      launch_command,
      helper_container_name,
  };
}

}  // namespace naim::hostd
