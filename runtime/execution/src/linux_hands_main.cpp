#include "naim/execution/linux_hands_task.h"
#include "naim/execution/local_hands.h"

#include <boost/asio.hpp>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

using namespace naim::execution;
namespace {
Json owner_json(const std::filesystem::path &path) {
  if (!path.is_absolute() || path != path.lexically_normal() ||
      std::filesystem::canonical(path.parent_path()) != path.parent_path())
    throw std::invalid_argument(
        "Hands configuration requires a real absolute path");
  struct stat metadata{};
  if (::stat(path.parent_path().c_str(), &metadata) != 0 ||
      metadata.st_uid != ::geteuid() || (metadata.st_mode & 0077) != 0)
    throw std::invalid_argument(
        "Hands configuration requires a private owner folder");
  TaskFile file(path.parent_path(), path.filename(), {});
  if (::stat(file.descriptor_path().c_str(), &metadata) != 0 ||
      metadata.st_uid != ::geteuid() || (metadata.st_mode & 0077) != 0)
    throw std::invalid_argument(
        "Hands configuration requires a private owner file");
  return Json::parse(file.read_bytes(256 * 1024));
}
bool within(const std::filesystem::path &path,
            const std::filesystem::path &parent) {
  const auto relative = path.lexically_relative(parent);
  if (path == parent)
    return true;
  if (relative.empty() || relative.is_absolute())
    return false;
  for (const auto &part : relative)
    if (part == "..")
      return false;
  return true;
}
void protect(const std::filesystem::path &path,
             const LinuxSandboxScope &scope) {
  if (within(path, scope.workspace))
    throw std::invalid_argument(
        "The task copy cannot contain Head control files");
  for (const auto &mount : scope.runtime)
    if (within(path, std::filesystem::canonical(mount.source)))
      throw std::invalid_argument(
          "Runtime mounts cannot expose Head control files");
}
int serve(const std::filesystem::path &configuration) {
  const auto source = owner_json(configuration);
  if (source.at("version") != 1)
    throw std::invalid_argument("Unsupported Hands configuration version");
  LinuxHandsTaskConfig config;
  config.principal = source.at("principal").get<std::string>();
  config.grant_id = source.at("grantId").get<std::string>();
  config.source_id = source.at("sourceId").get<std::string>();
  config.private_state = source.at("privateState").get<std::string>();
  config.scope.task_id = source.at("taskId").get<std::string>();
  config.scope.workspace = source.at("workspace").get<std::string>();
  config.scope.launcher = source.at("launcher").get<std::string>();
  for (const auto &mount : source.at("runtime"))
    config.scope.runtime.push_back(
        {mount.at("source").get<std::string>(),
         mount.at("destination").get<std::string>()});
  config.scope.environment =
      source.at("environment").get<std::map<std::string, std::string>>();
  const auto access = source.at("access").get<std::string>();
  if (access != "observe" && access != "change")
    throw std::invalid_argument("Unknown workspace access");
  config.scope.access = access == "observe" ? ProcessResourceAccess::Observe
                                            : ProcessResourceAccess::Change;
  config.scope.runtime_limit = std::chrono::milliseconds(
      source.at("runtimeLimitMs").get<std::int64_t>());
  const std::filesystem::path authorization =
      source.at("authorizationFile").get<std::string>();
  const std::filesystem::path endpoint =
      source.at("endpoint").get<std::string>();
  const auto uid = source.at("headUid").get<std::uint64_t>();
  protect(configuration, config.scope);
  protect(authorization, config.scope);
  protect(endpoint, config.scope);
  auto authority = [authorization, principal = config.principal,
                    grant = config.grant_id,
                    task = config.scope.task_id](bool changing) {
    // A materialized Head grant, not a second model policy. Head owns this
    // private file and must stop the scope when it revokes running work.
    const auto current = owner_json(authorization);
    if (current.at("principal") != principal ||
        current.at("grantId") != grant || current.at("taskId") != task ||
        !current.at("read").get<bool>() ||
        (changing && !current.at("write").get<bool>()))
      throw std::runtime_error(
          "The retained Head grant does not permit this task operation");
  };
  authority(false);
  const bool changing = config.scope.access == ProcessResourceAccess::Change;
  LinuxHandsTask task(std::move(config), authority);
  if (source.at("bindingId") != task.BindingId())
    throw std::invalid_argument(
        "The service binding does not match its task grant and source");
  LocalHandsServer server(endpoint, uid,
                          source.at("bindingId").get<std::string>(),
                          [&](const auto &operation, const auto &request) {
                            return task.Call(operation, request);
                          });
  boost::asio::io_context io;
  boost::asio::steady_timer grant_watch(io);
  bool shutting_down = false;
  std::function<void()> check_grant;
  check_grant = [&] {
    grant_watch.expires_after(std::chrono::milliseconds(250));
    grant_watch.async_wait([&](const boost::system::error_code &error) {
      if (error || shutting_down)
        return;
      try {
        authority(changing);
      } catch (const std::exception &) {
        task.Call("scope_stop", Json::object());
        std::cerr << "The current Head grant is unavailable; task admission is "
                     "closed\n";
        return;
      }
      check_grant();
    });
  };
  check_grant();
  boost::asio::signal_set signals(io, SIGINT, SIGTERM);
  signals.async_wait([&](const boost::system::error_code &error, int) {
    if (!error) {
      shutting_down = true;
      grant_watch.cancel();
      task.Shutdown();
    }
  });
  std::cout << "Local execution service ready\n" << std::flush;
  io.run();
  return 0;
}
} // namespace
int main(int argc, char **argv) {
  try {
    if (argc == 3 && std::string(argv[1]) == "serve")
      return serve(argv[2]);
    if (argc == 6 && std::string(argv[1]) == "call") {
      std::string payload;
      char bytes[8192];
      while (std::cin.read(bytes, sizeof(bytes)) || std::cin.gcount()) {
        if (payload.size() + std::cin.gcount() > 512 * 1024)
          throw std::invalid_argument(
              "The Hands request exceeds its byte limit");
        payload.append(bytes, static_cast<std::size_t>(std::cin.gcount()));
      }
      LocalHandsClient client(argv[2], ::geteuid(), argv[3]);
      std::size_t parsed = 0;
      const auto timeout = std::stoll(argv[5], &parsed);
      if (parsed != std::string(argv[5]).size())
        throw std::invalid_argument("The Hands timeout must be an integer");
      std::cout << client
                       .Call(argv[4], Json::parse(payload),
                             std::chrono::milliseconds(timeout))
                       .dump()
                << '\n';
      return 0;
    }
    throw std::invalid_argument("Usage: naim-hands-linux serve CONFIG | call "
                                "ENDPOINT BINDING_ID OPERATION "
                                "TIMEOUT_MS (JSON on stdin)");
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
