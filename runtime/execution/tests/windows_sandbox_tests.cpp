#include "naim/execution/detail/path_codec.h"
#include "naim/execution/detail/windows_support.h"
#include "naim/execution/task_files.h"
#include "naim/execution/windows_sandbox.h"
#include <aclapi.h>
#include <iostream>
#include <stdexcept>
#include <winsock2.h>

using namespace naim::execution;
using namespace std::chrono_literals;
namespace win = naim::execution::detail::windows;
namespace {
void expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
WindowsSandboxScope scope(const std::filesystem::path &root,
                          const std::string &id, ProcessResourceAccess access) {
  WindowsSandboxScope result;
  result.task_id = id;
  result.workspace = root / id;
  win::private_directory(result.workspace);
  TaskFile::write(result.workspace, "source.txt", "allowed bytes", {});
  result.runtime.push_back({root / "runtime", root / "runtime"});
  result.access = access;
  result.runtime_limit = 5s;
  std::wstring system(32768, L'\0');
  const auto size =
      GetWindowsDirectoryW(system.data(), static_cast<UINT>(system.size()));
  system.resize(size);
  result.environment["SystemRoot"] = win::utf8(system);
  return result;
}
std::pair<ProcessState, std::string> run(WindowsSandbox &sandbox,
                                         const std::filesystem::path &root,
                                         const std::string &id,
                                         const std::vector<std::string> &args) {
  ProcessStartRequest request;
  request.task_id = id;
  request.executable = root / "runtime/probe.exe";
  request.working_directory = sandbox.Workspace();
  request.arguments = args;
  auto launch = sandbox.Admit(request);
  launch.output_path = root / ("output-" + win::nonce());
  ProcessSession process(launch);
  const auto state = process.Wait(8s);
  const auto output = process.Read(0, 65536).bytes;
  if (!state.exited || !state.output_closed)
    throw std::runtime_error(
        "An AppContainer process did not reach a real terminal state");
  return {state, output};
}
WORD entry_count(const std::filesystem::path &path) {
  PACL acl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  const auto status = GetNamedSecurityInfoW(
      path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
      nullptr, &acl, nullptr, &descriptor);
  expect(status == ERROR_SUCCESS && acl, "Cannot read the parent folder ACL");
  const auto count = acl->AceCount;
  LocalFree(descriptor);
  return count;
}
// A process whose current folder is a parent of the runtime folder holds a
// handle without delete sharing. Grants and revocations must still succeed.
void check_parent_in_use(const std::filesystem::path &root) {
  const auto before = entry_count(root);
  const auto previous = std::filesystem::current_path();
  std::filesystem::current_path(root);
  struct Restore {
    std::filesystem::path value;
    ~Restore() {
      std::error_code ignored;
      std::filesystem::current_path(value, ignored);
    }
  } restore{previous};
  {
    WindowsSandbox parent(
        scope(root, "parent-task", ProcessResourceAccess::Observe));
    const auto read =
        run(parent, root, "parent-task",
            {"read", win::utf8((parent.Workspace() / "source.txt").native())});
    expect(read.first.exit_code == 0 &&
               read.second.find("allowed bytes") != std::string::npos,
           "A task did not start while its parent was a current folder");
    expect(entry_count(root) > before,
           "The task got no traversal entry on its parent folder");
  }
  expect(entry_count(root) == before,
         "The task kept its traversal entry on its parent folder");
}
void check(const std::filesystem::path &root,
           const std::filesystem::path &probe) {
  win::private_directory(root / "runtime");
  std::filesystem::copy_file(probe, root / "runtime/probe.exe");
  check_parent_in_use(root);
  TaskFile::write(root, "secret", "private Head value", {});
  WindowsSandbox change(
      scope(root, "change-task", ProcessResourceAccess::Change));
  // Other Head calls can reopen private storage while this task is live.
  // Existing traversal grants must survive that operation.
  win::private_directory(root);
  const auto read =
      run(change, root, "change-task",
          {"read", win::utf8((change.Workspace() / "source.txt").native())});
  expect(read.first.exit_code == 0 &&
             read.second.find("allowed bytes") != std::string::npos,
         "An AppContainer cannot read its admitted copy");
  const auto write =
      run(change, root, "change-task",
          {"write", win::utf8((change.Workspace() / "changed.txt").native())});
  expect(write.first.exit_code == 0 &&
             write.second.find("WRITTEN") != std::string::npos,
         "An AppContainer cannot change its private working copy");
  TaskFile::write(change.Workspace(), "head-created/nested.txt", "head save",
                  {});
  TaskFile::write(change.Workspace(), "source.txt", "head replacement", {});
  const auto head_created = run(
      change, root, "change-task",
      {"read",
       win::utf8((change.Workspace() / "head-created/nested.txt").native())});
  const auto head_replaced =
      run(change, root, "change-task",
          {"read", win::utf8((change.Workspace() / "source.txt").native())});
  expect(head_created.first.exit_code == 0 &&
             head_created.second.find("head save") != std::string::npos &&
             head_replaced.first.exit_code == 0 &&
             head_replaced.second.find("head replacement") != std::string::npos,
         "A Head save removed the task's file access");
  const auto secret = run(change, root, "change-task",
                          {"read", win::utf8((root / "secret").native())});
  expect(secret.first.exit_code == 5 &&
             secret.second.find("DENIED:5") != std::string::npos,
         "An AppContainer read Head-private state");
  WindowsSandbox observe(
      scope(root, "observe-task", ProcessResourceAccess::Observe));
  const auto denied =
      run(observe, root, "observe-task",
          {"write", win::utf8((observe.Workspace() / "changed.txt").native())});
  expect(denied.first.exit_code == 5 &&
             denied.second.find("DENIED:5") != std::string::npos &&
             !std::filesystem::exists(observe.Workspace() / "changed.txt"),
         "An observational task changed its working copy");
  const auto other =
      run(change, root, "change-task",
          {"read", win::utf8((observe.Workspace() / "source.txt").native())});
  expect(other.first.exit_code == 5 &&
             other.second.find("DENIED:5") != std::string::npos,
         "An AppContainer read another task's working copy");
  WSADATA data{};
  expect(WSAStartup(MAKEWORD(2, 2), &data) == 0,
         "Cannot initialize the network fixture");
  const auto listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  expect(listener != INVALID_SOCKET, "Cannot create the network fixture");
  struct Close {
    SOCKET value;
    ~Close() {
      closesocket(value);
      WSACleanup();
    }
  } close{listener};
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  expect(bind(listener, reinterpret_cast<sockaddr *>(&address),
              sizeof(address)) == 0 &&
             listen(listener, 4) == 0,
         "Cannot listen on the loopback fixture");
  int size = sizeof(address);
  expect(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &size) ==
             0,
         "Cannot read the network fixture port");
  const auto port = std::to_string(ntohs(address.sin_port));
  ProcessLaunch native;
  native.executable = probe;
  native.working_directory = root;
  native.arguments = {"connect", port};
  native.environment =
      scope(root, "network-control", ProcessResourceAccess::Observe)
          .environment;
  native.output_path = root / "network-control.output";
  {
    ProcessSession control(native);
    expect(control.Wait(5s).exit_code == 0,
           "The network denial fixture has no reachable listener");
  }
  const auto network = run(change, root, "change-task", {"connect", port});
  expect(network.first.exit_code == 5 &&
             network.second.find("DENIED") != std::string::npos,
         "An AppContainer connected to a host loopback listener");
  std::cout << "Windows AppContainer: parent folder in use, private copy "
               "read/write, real token, Head isolation, observe-only access, "
               "task separation and denied loopback PASS\n";
}
} // namespace
int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  const auto root = std::filesystem::temp_directory_path() /
                    ("naim-windows-isolation-" + win::nonce());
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
