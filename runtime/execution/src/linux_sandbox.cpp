#include "naim/execution/linux_sandbox.h"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <utility>
#if defined(__linux__)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim::execution {
namespace {
void text(std::string_view value) {
  if (value.find('\0') != std::string_view::npos)
    throw std::invalid_argument("Sandbox fields cannot contain null bytes");
}
void require_absolute(const std::filesystem::path &path) {
  text(path.generic_string());
  if (!path.is_absolute() || path != path.lexically_normal())
    throw std::invalid_argument("A sandbox path must be absolute and normal");
}
bool within(const std::filesystem::path &path,
            const std::filesystem::path &parent) {
  const auto relative = path.lexically_relative(parent);
  return path == parent ||
         (!relative.empty() && !relative.is_absolute() &&
          std::none_of(relative.begin(), relative.end(),
                       [](const auto &part) { return part == ".."; }));
}
#if defined(__linux__)
void disjoint(const std::filesystem::path &first,
              const std::filesystem::path &second) {
  if (within(first, second) || within(second, first))
    throw std::invalid_argument("Sandbox mounts must have separate scopes");
}
#endif
} // namespace

LinuxSandbox::LinuxSandbox(LinuxSandboxScope scope) : scope_(std::move(scope)) {
#if !defined(__linux__)
  throw std::runtime_error(
      "Linux process isolation is unavailable on this host");
#else
  text(scope_.task_id);
  if (::geteuid() == 0)
    throw std::invalid_argument(
        "Hands must use an unprivileged execution identity");
  if (scope_.task_id.empty() || scope_.runtime.empty() ||
      scope_.runtime_limit.count() < 0 ||
      (scope_.access != ProcessResourceAccess::Observe &&
       scope_.access != ProcessResourceAccess::Change))
    throw std::invalid_argument(
        "A sandbox requires a task, runtime and access scope");
  require_absolute(scope_.launcher);
  require_absolute(scope_.workspace);
  if (scope_.workspace == "/" ||
      std::filesystem::canonical(scope_.workspace) != scope_.workspace)
    throw std::invalid_argument(
        "The task copy cannot use a symbolic folder path");
  struct stat metadata{};
  if (::lstat(scope_.launcher.c_str(), &metadata) != 0 ||
      !S_ISREG(metadata.st_mode) || metadata.st_uid != 0 ||
      (metadata.st_mode & (0022 | S_ISUID | S_ISGID)) != 0 ||
      ::access(scope_.launcher.c_str(), X_OK))
    throw std::invalid_argument(
        "The sandbox launcher must be a protected system executable");
  for (auto parent = scope_.launcher.parent_path();;
       parent = parent.parent_path()) {
    if (::lstat(parent.c_str(), &metadata) != 0 || !S_ISDIR(metadata.st_mode) ||
        metadata.st_uid != 0 || (metadata.st_mode & 0022) != 0)
      throw std::invalid_argument(
          "The sandbox launcher path must be protected by the system");
    if (parent == parent.root_path())
      break;
  }
  if (::lstat(scope_.workspace.c_str(), &metadata) != 0 ||
      !S_ISDIR(metadata.st_mode) || metadata.st_uid != ::geteuid() ||
      (metadata.st_mode & 0077) != 0)
    throw std::invalid_argument("The task copy must be a private owner folder");
  std::map<std::pair<dev_t, ino_t>, std::pair<nlink_t, nlink_t>> links;
  for (const auto &entry :
       std::filesystem::recursive_directory_iterator(scope_.workspace)) {
    if (::lstat(entry.path().c_str(), &metadata) != 0 ||
        (!S_ISREG(metadata.st_mode) && !S_ISDIR(metadata.st_mode) &&
         !S_ISLNK(metadata.st_mode)))
      throw std::invalid_argument(
          "The task copy contains a special file or an external file link");
    if (S_ISREG(metadata.st_mode) && metadata.st_nlink > 1) {
      auto &count = links[{metadata.st_dev, metadata.st_ino}];
      ++count.first;
      count.second = metadata.st_nlink;
    }
  }
  for (const auto &[identity, count] : links) {
    (void)identity;
    if (count.first != count.second)
      throw std::invalid_argument(
          "The task copy has a file link outside its scope");
  }
  for (std::size_t index = 0; index < scope_.runtime.size(); ++index) {
    auto &mount = scope_.runtime[index];
    require_absolute(mount.source);
    require_absolute(mount.destination);
    mount.source = std::filesystem::canonical(mount.source);
    disjoint(mount.source, scope_.workspace);
    for (const auto &reserved :
         {"/workspace", "/proc", "/dev", "/tmp", "/run", "/home"})
      disjoint(mount.destination, reserved);
    for (std::size_t previous = 0; previous < index; ++previous)
      disjoint(mount.destination, scope_.runtime[previous].destination);
  }
  for (const auto &[name, value] : scope_.environment) {
    text(name);
    text(value);
    if (name.empty() || name.find('=') != std::string::npos)
      throw std::invalid_argument("Invalid sandbox environment name");
  }
#endif
}

ProcessLaunch LinuxSandbox::Admit(const ProcessStartRequest &request) const {
  if (request.task_id != scope_.task_id)
    throw std::invalid_argument(
        "The process does not belong to this task grant");
  require_absolute(request.executable);
  auto directory = request.working_directory;
  text(directory.generic_string());
  if (!directory.is_absolute())
    directory = "/workspace" / directory;
  directory = directory.lexically_normal();
  if (!within(directory, "/workspace"))
    throw std::invalid_argument(
        "The process working folder must be in the task copy");
  for (const auto &argument : request.arguments)
    text(argument);
  ProcessLaunch launch;
  launch.executable = scope_.launcher;
  launch.working_directory = scope_.workspace;
  launch.environment = {}; // The helper also receives no Head environment.
  launch.mode = request.mode;
  launch.rows = request.rows;
  launch.columns = request.columns;
  launch.resource_access = scope_.access;
  launch.runtime_limit = scope_.runtime_limit;
  launch.arguments = {"--unshare-all",
                      "--unshare-user",
                      "--disable-userns",
                      "--assert-userns-disabled",
                      "--die-with-parent",
                      "--cap-drop",
                      "ALL"};
  // Native terminal sessions already own a fresh controlling PTY and session.
  // A second setsid would remove job control from that private terminal.
  if (request.mode == ProcessMode::Pipe)
    launch.arguments.push_back("--new-session");
  for (const auto &mount : scope_.runtime)
    launch.arguments.insert(
        launch.arguments.end(),
        {"--ro-bind", mount.source.string(), mount.destination.string()});
  launch.arguments.insert(
      launch.arguments.end(),
      {"--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp", "--tmpfs", "/run",
       "--tmpfs", "/home",
       scope_.access == ProcessResourceAccess::Observe ? "--ro-bind" : "--bind",
       scope_.workspace.string(), "/workspace", "--chdir", directory.string(),
       "--clearenv"});
  for (const auto &[name, value] : scope_.environment)
    launch.arguments.insert(launch.arguments.end(), {"--setenv", name, value});
  launch.arguments.insert(launch.arguments.end(),
                          {"--", request.executable.string()});
  launch.arguments.insert(launch.arguments.end(), request.arguments.begin(),
                          request.arguments.end());
  return launch;
}

const std::filesystem::path &LinuxSandbox::Workspace() const noexcept {
  return scope_.workspace;
}
} // namespace naim::execution
