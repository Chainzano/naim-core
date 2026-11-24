#include "naim/execution/detail/path_codec.h"
#include "naim/execution/detail/task_file_descriptor.h"
#include "naim/execution/detail/windows_support.h"
#include "naim/execution/local_hands.h"
#include "naim/execution/windows_hands_task.h"
#include <array>
#include <atomic>
#include <chrono>
#include <io.h>
#include <iostream>
#include <mutex>
#include <thread>

using namespace naim::execution;
namespace win = naim::execution::detail::windows;
namespace {
HANDLE shutdown_event = nullptr;
BOOL WINAPI console_stop(DWORD) {
  return shutdown_event && SetEvent(shutdown_event);
}
Json configuration(const std::filesystem::path &path) {
  if (!path.is_absolute() || path != path.lexically_normal())
    throw std::invalid_argument(
        "Hands configuration requires an absolute normal path");
  auto parent = win::open_directory(path.parent_path());
  win::require_private(parent.get());
  TaskFile file(path.parent_path(), path.filename(), {});
  detail::TaskFileDescriptor descriptor(file.duplicate_descriptor());
  win::require_private(
      reinterpret_cast<HANDLE>(::_get_osfhandle(descriptor.value)));
  return Json::parse(file.read_bytes(256 * 1024));
}
int serve(const std::filesystem::path &path) {
  const auto source = configuration(path);
  if (source.at("version") != 1 ||
      source.at("headSid") != win::current_user_sid())
    throw std::invalid_argument(
        "The Windows task owner has another version or Head SID");
  const auto startup = path.filename().native() + L".startup.json";
  const auto status = [&](const char *state, const std::string &message = {}) {
    TaskFile::write(path.parent_path(), startup,
                    Json{{"state", state},
                         {"bindingId", source.at("bindingId")},
                         {"pid", GetCurrentProcessId()},
                         {"message", message}}
                        .dump(),
                    {});
  };
  status("starting");
  try {
    WindowsHandsTaskConfig config;
    config.principal = source.at("principal").get<std::string>();
    config.grant_id = source.at("grantId").get<std::string>();
    config.source_id = source.at("sourceId").get<std::string>();
    config.scope.task_id = source.at("taskId").get<std::string>();
    config.private_state =
        detail::path_from_bytes(source.at("privateState").get<std::string>());
    config.scope.workspace =
        detail::path_from_bytes(source.at("workspace").get<std::string>());
    config.scope.launcher =
        detail::path_from_bytes(source.at("launcher").get<std::string>());
    config.scope.environment =
        source.at("environment").get<std::map<std::string, std::string>>();
    config.scope.runtime_limit = std::chrono::milliseconds(
        source.at("runtimeLimitMs").get<std::int64_t>());
    const auto access = source.at("access").get<std::string>();
    if (access != "observe" && access != "change")
      throw std::invalid_argument("Unknown native task access");
    config.scope.access = access == "change" ? ProcessResourceAccess::Change
                                             : ProcessResourceAccess::Observe;
    const auto authorization = detail::path_from_bytes(
        source.at("authorizationFile").get<std::string>());
    const auto endpoint =
        detail::path_from_bytes(source.at("endpoint").get<std::string>());
    for (const auto &runtime : source.at("runtime"))
      config.scope.runtime.push_back(
          {detail::path_from_bytes(runtime.at("source").get<std::string>()),
           detail::path_from_bytes(
               runtime.at("destination").get<std::string>())});
    for (const auto &secret :
         {path, authorization, endpoint, config.private_state}) {
      if (win::path_within(secret, config.scope.workspace))
        throw std::invalid_argument(
            "The task copy cannot contain Head control state");
      for (const auto &runtime : config.scope.runtime)
        if (win::path_within(secret, runtime.source))
          throw std::invalid_argument(
              "Task runtime cannot expose Head control state");
    }
    auto authority = [authorization, principal = config.principal,
                      grant = config.grant_id, source_id = config.source_id,
                      task = config.scope.task_id](bool changing) {
      const auto current = configuration(authorization);
      if (current.at("principal") != principal ||
          current.at("grantId") != grant ||
          current.at("sourceId") != source_id || current.at("taskId") != task ||
          !current.at("read").get<bool>() ||
          (changing && !current.at("write").get<bool>()))
        throw std::runtime_error(
            "The retained Head grant does not permit this task operation");
    };
    authority(false);
    const bool changing = config.scope.access == ProcessResourceAccess::Change;
    WindowsHandsTask task(std::move(config), authority);
    if (task.BindingId() != source.at("bindingId").get<std::string>())
      throw std::invalid_argument(
          "The Windows service has another task binding");
    // After a Head stop, the task keeps its files for later reads. It exits
    // when no call came for this period.
    constexpr auto stopped_idle = std::chrono::minutes(2);
    std::mutex activity;
    auto last_call = std::chrono::steady_clock::now();
    bool head_stopped = false;
    LocalHandsServer server(endpoint, source.at("headSid").get<std::string>(),
                            task.BindingId(),
                            [&](const auto &operation, const auto &argument) {
                              struct Activity {
                                std::mutex &mutex;
                                std::chrono::steady_clock::time_point &time;
                                ~Activity() {
                                  const std::lock_guard lock(mutex);
                                  time = std::chrono::steady_clock::now();
                                }
                              } record{activity, last_call};
                              auto result = task.Call(operation, argument);
                              if (operation == "scope_stop") {
                                const std::lock_guard lock(activity);
                                head_stopped = true;
                              }
                              return result;
                            });
    win::Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event)
      win::fail("The Windows task stop event is unavailable");
    shutdown_event = event.get();
    SetConsoleCtrlHandler(console_stop, TRUE);
    struct HandlerGuard {
      ~HandlerGuard() {
        SetConsoleCtrlHandler(console_stop, FALSE);
        shutdown_event = nullptr;
      }
    } handler_guard;
    // The task stops with its owner. The grant check runs when a file in the
    // grant folder changes, with a periodic check as a fallback.
    win::Handle owner(OpenProcess(SYNCHRONIZE, FALSE,
                                  source.at("ownerProcessId").get<DWORD>()));
    if (!owner)
      win::fail("The task owner process is unavailable");
    const HANDLE grant_change = FindFirstChangeNotificationW(
        authorization.parent_path().c_str(), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE);
    if (grant_change == INVALID_HANDLE_VALUE)
      win::fail("The task grant notification is unavailable");
    struct ChangeGuard {
      HANDLE handle;
      ~ChangeGuard() { FindCloseChangeNotification(handle); }
    } change_guard{grant_change};
    const std::array<HANDLE, 3> signals{event.get(), owner.get(), grant_change};
    status("ready");
    bool write_revoked = false;
    for (;;) {
      const auto signal = WaitForMultipleObjects(
          static_cast<DWORD>(signals.size()), signals.data(), FALSE, 5000);
      if (signal == WAIT_FAILED)
        win::fail("The task owner wait failed");
      if (signal == WAIT_OBJECT_0 || signal == WAIT_OBJECT_0 + 1)
        break;
      if (signal == WAIT_OBJECT_0 + 2 &&
          !FindNextChangeNotification(grant_change))
        win::fail("The task grant notification failed");
      try {
        authority(false);
      } catch (const std::exception &) {
        task.Shutdown();
        status("stopped");
        return 0;
      }
      if (changing && !write_revoked) {
        try {
          authority(true);
        } catch (const std::exception &) {
          task.Call("scope_stop", Json::object());
          write_revoked = true;
        }
      }
      const std::lock_guard lock(activity);
      if (head_stopped &&
          std::chrono::steady_clock::now() - last_call >= stopped_idle)
        break;
    }
    task.Shutdown();
    status("stopped");
    return 0;
  } catch (const std::exception &error) {
    status("failed", error.what());
    throw;
  }
}
} // namespace
int wmain(int argc, wchar_t **argv) {
  try {
    if (argc == 3 && std::wstring(argv[1]) == L"serve")
      return serve(argv[2]);
    if (argc == 3 && std::wstring(argv[1]) == L"daemon") {
      const auto source = configuration(argv[2]);
      (void)source;
      std::wstring executable(32768, L'\0');
      const auto size = GetModuleFileNameW(
          nullptr, executable.data(), static_cast<DWORD>(executable.size()));
      if (!size || size >= executable.size())
        win::fail("The owner executable is unavailable");
      executable.resize(size);
      const auto path = std::filesystem::absolute(argv[2]);
      const auto system = win::system_directory().parent_path();
      win::spawn_detached(
          executable, {"serve", detail::path_bytes(path)}, path.parent_path(),
          {{"SystemRoot", win::utf8(system.native())},
           {"PATH", win::utf8(win::system_directory().native())}});
      return 0;
    }
    if (argc == 6 && std::wstring(argv[1]) == L"call") {
      std::string payload;
      char bytes[8192];
      while (std::cin.read(bytes, sizeof(bytes)) || std::cin.gcount()) {
        if (payload.size() + std::cin.gcount() > 512 * 1024)
          throw std::invalid_argument(
              "The Hands request exceeds its byte limit");
        payload.append(bytes, static_cast<std::size_t>(std::cin.gcount()));
      }
      LocalHandsClient client(argv[2], win::current_user_sid(),
                              win::utf8(argv[3]));
      std::size_t parsed = 0;
      const auto timeout = std::stoll(argv[5], &parsed);
      if (parsed != wcslen(argv[5]) || timeout < 1 || timeout > 30000)
        throw std::invalid_argument(
            "The observation timeout must be from 1 to 30000 ms");
      std::cout << client
                       .Call(win::utf8(argv[4]), Json::parse(payload),
                             std::chrono::milliseconds(timeout))
                       .dump()
                << '\n';
      return 0;
    }
    throw std::invalid_argument(
        "Usage: naim-hands-windows serve CONFIG | daemon CONFIG | call "
        "ENDPOINT BINDING OPERATION TIMEOUT_MS");
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
