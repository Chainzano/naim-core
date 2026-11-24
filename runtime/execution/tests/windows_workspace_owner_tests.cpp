#include "naim/execution/binary_codec.h"
#include "naim/execution/detail/path_codec.h"
#include "naim/execution/detail/windows_support.h"
#include "naim/execution/task_files.h"
#include "naim/execution/workspace_owner.h"
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace naim::execution;
using namespace std::chrono_literals;
namespace win = naim::execution::detail::windows;
namespace {
void expect(bool value, const std::string &message) {
  if (!value)
    throw std::runtime_error(message);
}
void revoke(const std::filesystem::path &root) {
  std::vector<win::Handle> workers;
  for (const auto &entry :
       std::filesystem::recursive_directory_iterator(root)) {
    if (entry.path().filename() != "config.json.startup.json")
      continue;
    const auto state = Json::parse(
        TaskFile(entry.path().parent_path(), entry.path().filename(), {})
            .read_bytes(65536));
    workers.emplace_back(
        OpenProcess(SYNCHRONIZE, FALSE, state.at("pid").get<DWORD>()));
    const auto path = entry.path().parent_path() / "grant.json";
    auto grant = Json::parse(
        TaskFile(path.parent_path(), path.filename(), {}).read_bytes(65536));
    grant["read"] = false;
    grant["write"] = false;
    TaskFile::write(path.parent_path(), path.filename(), grant.dump(), {});
  }
  // The worker sees the grant change at once. Its fallback check runs only
  // every 5 s, so this limit also checks the change notification.
  for (auto &worker : workers)
    if (worker)
      expect(WaitForSingleObject(worker.get(), 2000) == WAIT_OBJECT_0,
             "A revoked task worker did not stop");
}
void check(const std::filesystem::path &root,
           const std::filesystem::path &worker) {
  const auto source = root / L"source Кириллица";
  win::private_directory(source);
  TaskFile::write(source, L"имя.txt", "original\r\n", {});
  for (const auto *name : {"tasks", "bindings", "pipes"})
    win::private_directory(root / name);
  WorkspaceOwnerConfig config;
  config.endpoint = root / "rpc";
  config.head_sid = win::current_user_sid();
  config.sources = {
      {std::filesystem::canonical(source), std::filesystem::canonical(source)}};
  config.tasks.private_state = root / "tasks";
  config.tasks.runtime_root = root / "pipes";
  config.tasks.bindings_directory = root / "bindings";
  config.tasks.service_executable = worker;
  config.tasks.sandbox_launcher = worker;
  config.tasks.git_executable = win::system_directory() / "cmd.exe";
  config.tasks.public_runtime = {win::system_directory()};
  config.tasks.copy_limits.reserve_bytes = 0;
  auto server = std::make_unique<WorkspaceOwnerServer>(config);
  WorkspaceOwnerClient client(config.endpoint, win::current_user_sid());
  const auto call =
      [&](const std::string &operation, const Json &argument = Json::object(),
          const std::string &binding = {}, bool approved = false) {
        return client.Call("fixture-user", config.sources.front().head_root,
                           operation, argument, binding, approved, 10s);
      };
  try {
    expect(server->Idle(0ms) && !server->Idle(1h),
           "A new owner has an incorrect idle state");
    const auto prepared = call("scope_prepare", {{"access", "change"}});
    expect(prepared.at("status") == "ok", prepared.dump());
    expect(!server->Idle(0ms),
           "The owner is idle while the Head that called it runs");
    const std::string operation = "windows-task-create-0001";
    call("scope_create",
         {{"sourceId", prepared.at("sourceId")},
          {"operationId", operation},
          {"access", "change"}},
         {}, true);
    const auto until = std::chrono::steady_clock::now() + 20s;
    Json state;
    do {
      state = call("scope_creation_state", {{"operationId", operation}});
      if (state.at("status") != "creating")
        break;
      expect(std::chrono::steady_clock::now() < until,
             "Native task creation did not finish");
      std::this_thread::sleep_for(50ms);
    } while (true);
    expect(state.at("status") == "ok", state.dump());
    const auto binding = state.at("taskBindingId").get<std::string>();
    const auto started = call(
        "process_start",
        {{"operationId", "windows-process-start-0001"},
         {"taskId", operation},
         {"executable",
          detail::path_bytes(win::system_directory() / "cmd.exe")},
         {"arguments",
          {"/D", "/V:ON", "/C", "set /p value= & echo !value!> continued.txt"}},
         {"directory", "."},
         {"terminal", false},
         {"rows", 24},
         {"columns", 80}},
        binding);
    const auto session =
        started.at("session").at("sessionId").get<std::string>();
    const auto waiting = call(
        "process_wait", {{"sessionId", session}, {"timeoutMs", 50}}, binding);
    expect(waiting.at("waitTimedOut"),
           "The native task did not remain available for input: " +
               waiting.dump() + " output=" +
               call("process_read",
                    {{"sessionId", session}, {"cursor", 0}, {"count", 65536}},
                    binding)
                   .dump());
    server.reset();
    server = std::make_unique<WorkspaceOwnerServer>(config);
    expect(call("scope_bind").at("taskBindingId") == binding,
           "Proxy restart replaced its retained task");
    expect(
        call("process_list", Json::object(), binding).at("sessions").size() ==
            1,
        "Proxy restart lost or duplicated a process");
    call("process_write",
         {{"sessionId", session},
          {"operationId", "windows-process-input-0001"},
          {"contentBase64", encode_binary_base64("continued\r\n")},
          {"timeoutMs", 2000}},
         binding);
    const auto finished = call(
        "process_wait", {{"sessionId", session}, {"timeoutMs", 5000}}, binding);
    expect(finished.at("session").at("exitCode") == 0, finished.dump());
    const auto file = call("file_read", {{"path", "continued.txt"}}, binding);
    expect(decode_binary_base64(
               file.at("file").at("contentBase64").get<std::string>())
                   .find("continued") != std::string::npos,
           "The retained task lost its file output");
    expect(TaskFile(source, L"имя.txt", {}).read_bytes(100) == "original\r\n",
           "Task execution changed the original source");
    const auto stopped = call("scope_release", Json::object(), binding);
    expect(stopped.at("stopped") == true, stopped.dump());
    server.reset();
    revoke(root / "tasks");
    std::cout
        << "Windows owner: real private task, native process, proxy restart, "
           "retained input/output, original isolation and stop PASS\n";
  } catch (...) {
    const auto failure = std::current_exception();
    server.reset();
    try {
      revoke(root / "tasks");
    } catch (const std::exception &error) {
      std::cerr << "Cleanup: " << error.what() << '\n';
    }
    std::rethrow_exception(failure);
  }
}
} // namespace
int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  const auto root = std::filesystem::temp_directory_path() /
                    ("naim-windows-owner-" + win::nonce());
  try {
    win::private_directory(root);
    check(root, detail::path_from_bytes(argv[1]));
    std::filesystem::remove_all(root);
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    return 1;
  }
}
