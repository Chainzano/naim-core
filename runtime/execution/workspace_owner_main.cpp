#include "naim/execution/detail/task_file_descriptor.h"
#include "naim/execution/workspace_owner.h"
#include <boost/asio.hpp>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace naim::execution;
namespace {
Json read_config(const std::filesystem::path &path) {
  struct stat metadata{};
  if (!path.is_absolute() || path != path.lexically_normal() ||
      std::filesystem::canonical(path.parent_path()) != path.parent_path() ||
      ::lstat(path.parent_path().c_str(), &metadata) != 0 ||
      !S_ISDIR(metadata.st_mode) || metadata.st_uid != ::geteuid() ||
      (metadata.st_mode & 0077) != 0)
    throw std::invalid_argument(
        "The owner configuration needs a private owner folder");
  TaskFile file(path.parent_path(), path.filename(), {});
  if (::stat(file.descriptor_path().c_str(), &metadata) != 0 ||
      metadata.st_uid != ::geteuid() || (metadata.st_mode & 0077) != 0)
    throw std::invalid_argument(
        "The owner configuration needs a private owner file");
  return Json::parse(file.read_bytes(256 * 1024));
}
// A durable lease serializes recovery after a killed service. Only its own
// stale socket can be removed; a live instance retains this lock.
detail::TaskFileDescriptor endpoint_lease(const std::filesystem::path &path) {
  struct stat metadata{};
  if (!path.is_absolute() || path != path.lexically_normal() ||
      path.native().find('\0') != std::string::npos ||
      std::filesystem::canonical(path.parent_path()) != path.parent_path() ||
      ::lstat(path.parent_path().c_str(), &metadata) != 0 ||
      !S_ISDIR(metadata.st_mode) || metadata.st_uid != ::geteuid() ||
      (metadata.st_mode & 0077) != 0)
    throw std::invalid_argument(
        "The owner endpoint needs a private owner folder");
  detail::TaskFileDescriptor lease(
      ::open((path.string() + ".lock").c_str(),
             O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (lease.value < 0 || ::fstat(lease.value, &metadata) != 0 ||
      !S_ISREG(metadata.st_mode) || metadata.st_uid != ::geteuid() ||
      metadata.st_nlink != 1 || (metadata.st_mode & 0077) != 0 ||
      ::flock(lease.value, LOCK_EX | LOCK_NB) != 0)
    throw std::runtime_error(
        "Another workspace owner holds the endpoint lease");
  if (::lstat(path.c_str(), &metadata) == 0) {
    if (!S_ISSOCK(metadata.st_mode) || metadata.st_uid != ::geteuid() ||
        ::unlink(path.c_str()) != 0)
      throw std::runtime_error(
          "The stale owner endpoint could not be verified");
  } else if (errno != ENOENT)
    throw std::runtime_error("The owner endpoint is unavailable");
  return lease;
}
} // namespace
int main(int argc, char **argv) {
  try {
    if (argc != 2) {
      std::cerr << "Usage: naim-workspace-owner <private-configuration>\n";
      return 1;
    }
    const std::filesystem::path path = argv[1];
    const auto source = read_config(path);
    if (source.at("version") != 1)
      throw std::invalid_argument(
          "Unsupported workspace owner configuration version");
    WorkspaceOwnerConfig config;
    config.endpoint = source.at("endpoint").get<std::string>();
    config.head_uid = source.at("headUid").get<std::uint64_t>();
    config.tasks.private_state = source.at("privateState").get<std::string>();
    config.tasks.bindings_directory =
        source.at("bindingsDirectory").get<std::string>();
    config.tasks.runtime_root = source.at("runtimeRoot").get<std::string>();
    config.tasks.service_executable =
        source.at("serviceExecutable").get<std::string>();
    config.tasks.sandbox_launcher =
        source.at("sandboxLauncher").get<std::string>();
    config.tasks.git_executable =
        source.value("gitExecutable", std::string("/usr/bin/git"));
    config.tasks.active_tasks =
        source.at("activeTasksPerSource").get<std::size_t>();
    config.source_owners = source.at("sourceOwners").get<std::size_t>();
    for (const auto &mapping : source.at("sources"))
      config.sources.push_back({mapping.at("headRoot").get<std::string>(),
                                mapping.at("ownerRoot").get<std::string>()});
    for (const auto &runtime : source.at("publicRuntime"))
      if (std::filesystem::exists(runtime.get<std::string>()))
        config.tasks.public_runtime.emplace_back(runtime.get<std::string>());
    config.source_policy.protected_paths = {path.parent_path()};
    for (const auto &protected_path : source.at("protectedPaths"))
      config.source_policy.protected_paths.emplace_back(
          protected_path.get<std::string>());
    const auto lease = endpoint_lease(config.endpoint);
    WorkspaceOwnerServer server(std::move(config));
    boost::asio::io_context io;
    boost::asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&](const boost::system::error_code &error, int) {
      if (!error)
        io.stop();
    });
    io.run();
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
