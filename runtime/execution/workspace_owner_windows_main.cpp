#include "naim/execution/detail/path_codec.h"
#include "naim/execution/detail/task_file_descriptor.h"
#include "naim/execution/detail/windows_support.h"
#include "naim/execution/task_files.h"
#include "naim/execution/workspace_owner.h"
#include <chrono>
#include <io.h>
#include <iostream>

using namespace naim::execution;
namespace win = naim::execution::detail::windows;
namespace {
// The owner stops when all Heads that called it are closed and no call came
// for this period. A Head starts a new owner on its next workspace call.
constexpr std::chrono::minutes idle_exit{5};
constexpr DWORD idle_check_ms = 10000;
HANDLE shutdown_event = nullptr;
BOOL WINAPI console_stop(DWORD) {
  return shutdown_event && SetEvent(shutdown_event);
}
WorkspaceOwnerConfig read(const std::filesystem::path &path) {
  if (!path.is_absolute() || path != path.lexically_normal())
    throw std::invalid_argument(
        "The owner configuration requires an absolute normal path");
  auto parent = win::open_directory(path.parent_path());
  win::require_private(parent.get());
  TaskFile file(path.parent_path(), path.filename(), {});
  detail::TaskFileDescriptor descriptor(file.duplicate_descriptor());
  win::require_private(
      reinterpret_cast<HANDLE>(::_get_osfhandle(descriptor.value)));
  const auto source = Json::parse(file.read_bytes(256 * 1024));
  if (source.at("version") != 1 ||
      source.at("headSid") != win::current_user_sid())
    throw std::invalid_argument(
        "The owner configuration has another version or Head SID");
  WorkspaceOwnerConfig config;
  config.head_sid = source.at("headSid").get<std::string>();
  const auto path_field = [&](const char *field) {
    return detail::path_from_bytes(source.at(field).get<std::string>());
  };
  config.endpoint = path_field("endpoint");
  config.tasks.private_state = path_field("privateState");
  config.tasks.runtime_root = path_field("runtimeRoot");
  config.tasks.bindings_directory = path_field("bindingsDirectory");
  config.tasks.service_executable = path_field("serviceExecutable");
  config.tasks.sandbox_launcher = path_field("sandboxLauncher");
  config.tasks.git_executable = path_field("gitExecutable");
  config.tasks.active_tasks =
      source.at("activeTasksPerSource").get<std::size_t>();
  config.source_owners = source.at("sourceOwners").get<std::size_t>();
  for (const auto &runtime : source.at("publicRuntime"))
    config.tasks.public_runtime.push_back(
        detail::path_from_bytes(runtime.get<std::string>()));
  for (const auto &mapping : source.at("sources"))
    config.sources.push_back(
        {detail::path_from_bytes(mapping.at("headRoot").get<std::string>()),
         detail::path_from_bytes(mapping.at("ownerRoot").get<std::string>())});
  config.source_policy.protected_paths = {path.parent_path()};
  for (const auto &item : source.at("protectedPaths"))
    config.source_policy.protected_paths.push_back(
        detail::path_from_bytes(item.get<std::string>()));
  return config;
}
} // namespace
int wmain(int argc, wchar_t **argv) {
  try {
    if (argc == 2 && std::wstring(argv[1]) == L"--help") {
      std::cout << "Usage: naim-workspace-owner PRIVATE_CONFIGURATION | "
                   "--check-config PRIVATE_CONFIGURATION\n";
      return 0;
    }
    const bool check = argc == 3 && std::wstring(argv[1]) == L"--check-config";
    if (argc != 2 && !check)
      throw std::invalid_argument(
          "Select one private workspace owner configuration");
    auto config = read(argv[check ? 2 : 1]);
    if (check) {
      std::cout << "Windows workspace owner configuration and SID PASS\n";
      return 0;
    }
    const win::FileLock lease(
        config.endpoint.parent_path() /
            (config.endpoint.filename().native() + L".lease"),
        false);
    if (!lease)
      throw std::runtime_error(
          "Another workspace owner holds the endpoint lease");
    WorkspaceOwnerServer server(std::move(config));
    win::Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event)
      win::fail("The workspace owner stop event is unavailable");
    shutdown_event = event.get();
    SetConsoleCtrlHandler(console_stop, TRUE);
    while (WaitForSingleObject(event.get(), idle_check_ms) == WAIT_TIMEOUT &&
           !server.Idle(idle_exit)) {
    }
    SetConsoleCtrlHandler(console_stop, FALSE);
    shutdown_event = nullptr;
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
