#include "naim/execution/detail/windows_support.h"
#include "naim/execution/process_session.h"
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace naim::execution;
using namespace std::chrono_literals;
namespace win = naim::execution::detail::windows;
namespace {
void expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
std::filesystem::path executable() {
  std::wstring value(32768, L'\0');
  const auto count = GetModuleFileNameW(nullptr, value.data(),
                                        static_cast<DWORD>(value.size()));
  if (!count || count == value.size())
    win::fail("Fixture executable path is unavailable");
  value.resize(count);
  return value;
}
ProcessLaunch launch(const std::filesystem::path &root,
                     const std::string &fixture) {
  ProcessLaunch result;
  result.executable = executable();
  result.working_directory = root;
  result.output_path = root / (fixture + ".output");
  result.arguments = {"--fixture", fixture};
  std::wstring system(32768, L'\0');
  const auto count =
      GetWindowsDirectoryW(system.data(), static_cast<UINT>(system.size()));
  system.resize(count);
  result.environment["SystemRoot"] = win::utf8(system);
  // The fixture is linked to the SDK's test dependencies. Supply only their
  // configured loader path, rather than the parent's full environment.
  const auto path_size = GetEnvironmentVariableW(L"PATH", nullptr, 0);
  std::wstring loader_path(path_size, L'\0');
  if (path_size) {
    const auto used =
        GetEnvironmentVariableW(L"PATH", loader_path.data(), path_size);
    loader_path.resize(used);
    result.environment["PATH"] = win::utf8(loader_path);
  }
  return result;
}
int fixture(const std::string &name, int argc, char **argv) {
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
  if (name == "arguments") {
    for (int index = 3; index < argc; ++index)
      std::cout << argv[index] << '\n';
    return 7;
  }
  if (name == "interactive" || name == "terminal") {
    std::cout << "ready\n" << std::flush;
    std::string line;
    std::getline(std::cin, line);
    std::cout << "received:" << line << '\n' << std::flush;
    return 9;
  }
  if (name == "large") {
    std::cout << std::string(512000, 'x') << "tail\n" << std::flush;
    return 0;
  }
  if (name == "sleep") {
    std::this_thread::sleep_for(10s);
    return 0;
  }
  return 91;
}
void check(const std::filesystem::path &root) {
  auto arguments = launch(root, "arguments");
  arguments.arguments.insert(
      arguments.arguments.end(),
      {"space name", "%PATH%", "!literal!", "quote\"value", "trailing\\"});
  ProcessSession argv(arguments);
  const auto status = argv.Wait(5s);
  if (!status.exited || !status.output_closed || status.exit_code != 7)
    std::cerr << "Exit: " << status.exit_code.value_or(-1)
              << ", output closed: " << status.output_closed
              << ", error: " << status.output_error << '\n';
  expect(status.exited && status.output_closed && status.exit_code == 7,
         "The native process exit or output state is wrong");
  const auto bytes = argv.Read(0, 65536).bytes;
  for (const auto &value :
       {"space name", "%PATH%", "!literal!", "quote\"value", "trailing\\"})
    expect(bytes.find(value) != std::string::npos,
           "Native argv interpolation changed an argument");
  {
    ProcessSession input(launch(root, "interactive"));
    expect(input.Write("literal input\n", 2s) == 14,
           "Native input did not report the actual byte count");
    input.CloseInput();
    expect(input.Wait(5s).exit_code == 9,
           "Native input did not reach the process");
    expect(input.Read(0, 65536).bytes.find("received:literal input") !=
               std::string::npos,
           "Native input bytes changed");
  }
  {
    auto pty = launch(root, "terminal");
    pty.mode = ProcessMode::Terminal;
    ProcessSession terminal(pty);
    terminal.Resize(30, 100);
    terminal.Write("terminal input\r", 2s);
    const auto ended = terminal.Wait(5s);
    expect(ended.exited && ended.output_closed && ended.exit_code == 9,
           "The native terminal did not close cleanly");
    expect(terminal.Read(0, 65536).bytes.find("received:terminal input") !=
               std::string::npos,
           "Native terminal input changed");
  }
  {
    auto large = launch(root, "large");
    large.output_capacity = 4096;
    ProcessSession output(large);
    expect(output.Wait(5s).exit_code == 0, "A large output process failed");
    const auto retained = output.Read(0, 65536);
    expect(retained.expired && retained.bytes.size() == 4096 &&
               retained.bytes.find("tail") != std::string::npos,
           "Native output retention exceeded its bound or lost the tail");
  }
  {
    auto sleep = launch(root, "sleep");
    sleep.runtime_limit = 150ms;
    ProcessSession limited(sleep);
    const auto ended = limited.Wait(5s);
    expect(ended.exited && ended.output_closed && ended.runtime_expired,
           "The native runtime limit did not stop the job");
  }
  auto invalid = launch(root, "bad-directory");
  invalid.working_directory /= "missing";
  bool rejected = false;
  try {
    ProcessSession missing(invalid);
  } catch (const std::exception &) {
    rejected = true;
  }
  expect(rejected, "A missing working directory executed the process");
  std::cout << "Windows processes: exact argv, input, exit state, terminal, "
               "bounded output, deadline and working directory PASS\n";
}
} // namespace
int main(int argc, char **argv) {
  if (argc >= 3 && std::string(argv[1]) == "--fixture")
    return fixture(argv[2], argc, argv);
  const auto root = std::filesystem::temp_directory_path() /
                    ("naim-windows-process-" + win::nonce());
  try {
    win::private_directory(root);
    check(root);
    std::filesystem::remove_all(root);
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    return 1;
  }
}
