#include "naim/execution/linux_sandbox.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <map>
#include <stdexcept>
#include <utility>
#if defined(__linux__)
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__linux__) && !defined(__ANDROID__)
#include "linux/hands_cgroup.h"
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
std::string launcher_stamp(const std::filesystem::path &path) {
  struct stat metadata{};
  if (::lstat(path.c_str(), &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
      metadata.st_uid != 0 ||
      (metadata.st_mode & (0022 | S_ISUID | S_ISGID)) != 0)
    throw std::runtime_error("The protected sandbox launcher changed");
  return std::to_string(metadata.st_dev) + ":" +
         std::to_string(metadata.st_ino) + ":" +
         std::to_string(metadata.st_size) + ":" +
         std::to_string(metadata.st_mtim.tv_sec) + ":" +
         std::to_string(metadata.st_mtim.tv_nsec) + ":" +
         std::to_string(metadata.st_ctim.tv_sec) + ":" +
         std::to_string(metadata.st_ctim.tv_nsec);
}
std::string check_launcher_version(const std::filesystem::path &launcher) {
  struct Scratch {
    std::filesystem::path path;
    Scratch() {
      char name[] = "/tmp/naim-launcher-version-XXXXXX";
      const auto created = ::mkdtemp(name);
      if (!created)
        throw std::runtime_error(
            "Cannot create a private launcher check folder");
      path = created;
    }
    ~Scratch() {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    }
  } scratch;
  ProcessLaunch query;
  query.executable = launcher;
  query.arguments = {"--version"};
  query.working_directory = scratch.path;
  query.output_path = scratch.path / "version";
  query.output_capacity = 4096;
  query.runtime_limit = std::chrono::seconds(2);
  ProcessSession process(query);
  const auto state = process.Wait(std::chrono::seconds(3));
  if (state.exit_code != 0 || !state.output_closed || state.runtime_expired ||
      !state.output_error.empty())
    throw std::runtime_error("The sandbox launcher version check failed");
  const auto result = process.Read(0, 4096);
  std::string_view version = result.bytes;
  if (result.expired || !version.starts_with("bubblewrap "))
    throw std::runtime_error(
        "The configured launcher is not a supported bubblewrap binary");
  version.remove_prefix(11);
  while (!version.empty() && (version.back() == '\n' || version.back() == '\r'))
    version.remove_suffix(1);
  auto remaining = version;
  std::array<unsigned, 3> numbers{};
  for (std::size_t index = 0; index < numbers.size(); ++index) {
    const auto parsed = std::from_chars(
        remaining.data(), remaining.data() + remaining.size(), numbers[index]);
    if (parsed.ec != std::errc{} ||
        (index < 2 && (parsed.ptr == remaining.data() + remaining.size() ||
                       *parsed.ptr != '.')) ||
        (index == 2 && parsed.ptr != remaining.data() + remaining.size()))
      throw std::runtime_error("The sandbox launcher has an invalid version");
    remaining.remove_prefix(
        static_cast<std::size_t>(parsed.ptr - remaining.data()));
    if (index < 2)
      remaining.remove_prefix(1);
  }
  if (numbers < std::array<unsigned, 3>{0, 12, 0})
    throw std::runtime_error("Bubblewrap 0.12.0 or later is required; older "
                             "setup code is not admitted");
  return std::string(version);
}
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
#if !defined(__ANDROID__)
  if (const char *cgroup = std::getenv(detail::kHandsCgroupEnvironment)) {
    cgroup_ = cgroup;
    static_cast<void>(detail::OpenHandsCgroup(cgroup_));
  }
#endif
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
  launcher_stamp_ = launcher_stamp(scope_.launcher);
  launcher_version_ = check_launcher_version(scope_.launcher);
  if (launcher_stamp_ != launcher_stamp(scope_.launcher))
    throw std::runtime_error(
        "The sandbox launcher changed during admission setup");
#endif
}

ProcessLaunch LinuxSandbox::Admit(const ProcessStartRequest &request) const {
#if defined(__linux__)
  if (launcher_stamp_ != launcher_stamp(scope_.launcher))
    throw std::runtime_error(
        "Reopen the execution owner after its sandbox launcher changes");
#endif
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
  launch.linux_sandbox = true;
  launch.linux_cgroup = cgroup_;
  launch.arguments = {"--unshare-all",
                      "--unshare-user",
                      "--disable-userns",
                      "--assert-userns-disabled",
                      "--die-with-parent",
                      "--cap-drop",
                      "ALL"};
  // No --new-session: the process transport already starts each process in
  // its own session (a pipe process has no controlling terminal; a terminal
  // process owns its private PTY), so TIOCSTI has no terminal to reach. With
  // --new-session, bwrap moves the sandbox into a new session before its PID 1
  // sets PR_SET_PDEATHSIG. A group stop in that window ended only the outer
  // launcher, and the sandboxed command kept running.
  for (const auto &mount : scope_.runtime)
    launch.arguments.insert(
        launch.arguments.end(),
        {"--ro-bind", mount.source.string(), mount.destination.string()});
  launch.arguments.insert(
      launch.arguments.end(),
      {"--proc", "/proc", "--dev", "/dev", "--size", "268435456",
       "--tmpfs", "/tmp", "--size", "16777216", "--tmpfs", "/run",
       "--size", "67108864", "--tmpfs", "/home",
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
const std::string &LinuxSandbox::LauncherVersion() const noexcept {
  return launcher_version_;
}
} // namespace naim::execution
