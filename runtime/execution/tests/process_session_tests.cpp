#include "naim/execution/process_session.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <iostream>
#include <random>
#include <stdexcept>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

using namespace std::chrono_literals;
namespace {
int checks = 0;
void expect(bool condition, const char *message) {
  ++checks;
  if (!condition)
    throw std::runtime_error(message);
}
template <class F> void rejects(F run, const char *message) {
  bool rejected = false;
  try {
    run();
  } catch (const std::exception &) {
    rejected = true;
  }
  expect(rejected, message);
}

int fixture(const std::string &name, int argc, char **argv) {
  if (name == "interactive") {
    std::cout << "ready\n" << std::flush;
    std::string line;
    std::getline(std::cin, line);
    std::cout << "received:" << line << '\n' << std::flush;
    return 7;
  }
  if (name == "terminal") {
    if (!::isatty(STDIN_FILENO) || !::isatty(STDOUT_FILENO))
      return 91;
#ifdef IUTF8
    termios attributes{};
    if (::tcgetattr(STDIN_FILENO, &attributes) != 0 ||
        !(attributes.c_iflag & IUTF8))
      return 92;
#endif
    winsize size{};
    ::ioctl(STDIN_FILENO, TIOCGWINSZ, &size);
    std::cout << "initial:" << size.ws_row << ':' << size.ws_col << '\n'
              << std::flush;
    std::string line;
    std::getline(std::cin, line);
    ::ioctl(STDIN_FILENO, TIOCGWINSZ, &size);
    std::cout << "resized:" << size.ws_row << ':' << size.ws_col << '\n'
              << "\033[31mПривет 😀\033[0m\n"
              << std::flush;
    return 0;
  }
  if (name == "large") {
    std::cout << std::string(512000, 'x') << "tail\n" << std::flush;
    return 0;
  }
  if (name == "closed-output") {
    ::close(STDOUT_FILENO);
    ::close(STDERR_FILENO);
    std::this_thread::sleep_for(350ms);
    return 12;
  }
  if (name == "late-output") {
    const auto child = ::fork();
    if (child < 0)
      return 92;
    if (child == 0) {
      std::this_thread::sleep_for(200ms);
      std::cout << "late child output\n" << std::flush;
      ::_exit(0);
    }
    return 0;
  }
  if (name == "cancel-tree" || name == "cancel-after-root") {
    if (argc != 4)
      return 93;
    const auto child = ::fork();
    if (child < 0)
      return 94;
    if (child == 0) {
      std::this_thread::sleep_for(400ms);
      std::ofstream(argv[3]) << "child escaped cancellation";
      ::_exit(0);
    }
    std::cout << "tree ready\n" << std::flush;
    if (name == "cancel-after-root")
      return 0;
    int status;
    ::waitpid(child, &status, 0);
    return 0;
  }
  if (name == "environment") {
    if (std::getenv("MAGLEV_PROCESS_TEST_SHOULD_NOT_INHERIT"))
      return 95;
    const auto value = std::getenv("MAGLEV_PROCESS_TEST_VALUE");
    const auto empty = std::getenv("MAGLEV_PROCESS_TEST_EMPTY");
    std::cout << (value ? value : "missing") << ':'
              << (empty && empty[0] == '\0' ? "empty" : "wrong") << '\n';
    return 0;
  }
  if (name == "descriptor") {
    if (argc != 4)
      return 96;
    return ::fcntl(std::stoi(argv[3]), F_GETFD) == -1 && errno == EBADF ? 0
                                                                        : 97;
  }
  if (name == "backpressure") {
    std::this_thread::sleep_for(300ms);
    return 0;
  }
  if (name == "interrupt") {
    std::cout << "interrupt ready\n" << std::flush;
    for (;;)
      ::pause();
  }
  if (name == "closed-stdio-parent") {
    if (argc != 4)
      return 99;
    naim::execution::ProcessLaunch launch;
    launch.executable = std::filesystem::canonical(argv[0]);
    launch.arguments = {"--fixture", "interactive"};
    launch.working_directory = argv[3];
    launch.output_path = launch.working_directory / "closed-stdio-output";
    ::close(0);
    ::close(1);
    ::close(2);
    naim::execution::ProcessSession process(launch);
    if (process.Write("nested\n", 1s) != 7 || process.Wait(3s).exit_code != 7 ||
        process.Read(0, 1024).bytes != "ready\nreceived:nested\n")
      return 100;
    return 0;
  }
  return 98;
}

std::string output(naim::execution::ProcessSession &process) {
  return process.Read(0, 1024 * 1024).bytes;
}
void await_text(naim::execution::ProcessSession &process,
                std::string_view text) {
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (output(process).find(text) != std::string::npos)
      return;
    process.Wait(10ms);
  }
  throw std::runtime_error("process did not produce expected output: " +
                           std::string(text));
}
} // namespace

int main(int argc, char **argv) {
  if (argc >= 3 && std::string(argv[1]) == "--fixture")
    return fixture(argv[2], argc, argv);
  const auto root =
      std::filesystem::temp_directory_path() /
      ("maglev-session-" + std::to_string(std::random_device{}()));
  expect(std::filesystem::create_directory(root),
         "temporary directory collision");
  std::size_t sequence = 0;
  const auto launch = [&](std::string name) {
    naim::execution::ProcessLaunch request;
    request.executable = std::filesystem::canonical(argv[0]);
    request.arguments = {"--fixture", std::move(name)};
    request.working_directory = root;
    request.output_path = root / ("output-" + std::to_string(++sequence));
    return request;
  };
  try {
    {
      naim::execution::ProcessSession process(launch("interactive"));
      await_text(process, "ready");
      expect(!process.Wait(25ms).exited,
             "wait timeout completed a live process");
      expect(process.Write("hello\n", 1s) == 6, "input bytes were lost");
      const auto state = process.Wait(3s);
      expect(state.exited && state.output_closed && state.exit_code == 7,
             "real exit code or output completion was lost");
      expect(output(process) == "ready\nreceived:hello\n",
             "pipe output differs");
      expect(process.Wait(0ms).exit_code == 7,
             "second wait lost terminal state");
      rejects([&] { process.Write("late", 1s); },
              "input after exit was accepted");
    }
    {
      auto request = launch("terminal");
      request.mode = naim::execution::ProcessMode::Terminal;
      request.rows = 30;
      request.columns = 100;
      naim::execution::ProcessSession process(request);
      await_text(process, "initial:30:100");
      process.Resize(42, 132);
      rejects([&] { process.Resize(0, 80); },
              "zero terminal size was accepted");
      process.Write("continue\n", 1s);
      const auto state = process.Wait(3s);
      expect(state.exit_code == 0 && state.output_closed,
             "terminal did not complete");
      expect(output(process).find("resized:42:132") != std::string::npos,
             "native terminal size was not updated");
      expect(output(process).find("\033[31mПривет 😀\033[0m") !=
                 std::string::npos,
             "terminal altered UTF-8 or VT bytes");
    }
    {
      auto request = launch("large");
      request.output_capacity = 1024;
      naim::execution::ProcessSession process(request);
      expect(process.Wait(5s).exit_code == 0,
             "output retention stopped the process");
      const auto page = process.Read(0, 2048);
      expect(page.expired && page.bytes.size() == 1024 &&
                 page.bytes.ends_with("tail\n") && page.end_offset == 512005,
             "large output lost its cursor, suffix or expiry status");
      expect(std::filesystem::file_size(request.output_path) == 1024,
             "process output exceeded its disk bound");
    }
    {
      auto request = launch("interrupt");
      request.mode = naim::execution::ProcessMode::Terminal;
      naim::execution::ProcessSession process(request);
      await_text(process, "interrupt ready");
      process.Write(std::string_view("\003", 1), 1s);
      expect(process.Wait(3s).termination_signal == SIGINT,
             "terminal Control-C did not reach the foreground process");
    }
    {
      naim::execution::ProcessSession process(launch("closed-output"));
      const auto deadline = std::chrono::steady_clock::now() + 2s;
      while (!process.State().output_closed &&
             std::chrono::steady_clock::now() < deadline)
        process.Wait(5ms);
      const auto state = process.State();
      expect(state.output_closed && !state.exited,
             "output EOF was treated as process exit");
      expect(process.Wait(3s).exit_code == 12,
             "process with closed output lost exit status");
    }
    {
      naim::execution::ProcessSession process(launch("late-output"));
      const auto state = process.Wait(3s);
      expect(state.exit_code == 0 && state.output_closed &&
                 output(process) == "late child output\n",
             "root exit discarded descendant output");
    }
    {
      auto request = launch("cancel-tree");
      const auto marker = root / "escaped-child";
      request.arguments.push_back(marker.string());
      naim::execution::ProcessSession process(request);
      await_text(process, "tree ready");
      process.Terminate();
      const auto state = process.Wait(3s);
      expect(state.termination_signal == SIGKILL && state.output_closed,
             "process group cancellation did not stop its output");
      std::this_thread::sleep_for(450ms);
      expect(!std::filesystem::exists(marker),
             "child continued after group cancellation");
    }
    {
      auto request = launch("cancel-after-root");
      const auto marker = root / "escaped-late-child";
      request.arguments.push_back(marker.string());
      naim::execution::ProcessSession process(request);
      await_text(process, "tree ready");
      const auto deadline = std::chrono::steady_clock::now() + 3s;
      while (!process.State().exited &&
             std::chrono::steady_clock::now() < deadline)
        process.Wait(5ms);
      expect(process.State().exited && !process.State().output_closed,
             "late-writer fixture did not retain output after root exit");
      process.Terminate();
      expect(process.Wait(3s).output_closed,
             "root exit prevented cancellation of its late writer");
      std::this_thread::sleep_for(450ms);
      expect(!std::filesystem::exists(marker),
             "late writer continued after cancellation");
    }
    {
      ::setenv("MAGLEV_PROCESS_TEST_SHOULD_NOT_INHERIT", "private", 1);
      auto request = launch("environment");
      request.environment = {{"MAGLEV_PROCESS_TEST_VALUE", "declared"},
                             {"MAGLEV_PROCESS_TEST_EMPTY", ""}};
      naim::execution::ProcessSession process(request);
      expect(process.Wait(3s).exit_code == 0 &&
                 output(process) == "declared:empty\n",
             "process environment was inherited or changed");
      ::unsetenv("MAGLEV_PROCESS_TEST_SHOULD_NOT_INHERIT");
    }
    {
      const auto descriptor =
          ::open((root / "private").c_str(), O_CREAT | O_RDWR, 0600);
      expect(descriptor >= 0, "failed to create descriptor fixture");
      auto request = launch("descriptor");
      request.arguments.push_back(std::to_string(descriptor));
      naim::execution::ProcessSession process(request);
      const auto state = process.Wait(3s);
      ::close(descriptor);
      expect(state.exit_code == 0, "application descriptor leaked to process");
    }
    {
      naim::execution::ProcessSession process(launch("interactive"));
      process.CloseInput();
      rejects([&] { process.Write("closed", 1s); },
              "closed pipe accepted input");
      expect(process.Wait(3s).exit_code == 7,
             "closing stdin did not deliver EOF");
    }
    {
      naim::execution::ProcessSession process(launch("backpressure"));
      const auto start = std::chrono::steady_clock::now();
      const auto bytes = process.Write(std::string(8 * 1024 * 1024, 'a'), 25ms);
      expect(bytes < 8 * 1024 * 1024 &&
                 std::chrono::steady_clock::now() - start < 1s,
             "input backpressure ignored its observation timeout");
      process.Terminate();
      expect(process.Wait(3s).exited,
             "backpressured process could not be stopped");
    }
    {
      naim::execution::ProcessSession process(launch("backpressure"));
      process.Write(std::string(8 * 1024 * 1024, 'a'), 10ms);
      std::promise<void> entered;
      auto pending = std::async(std::launch::async, [&] {
        entered.set_value();
        try {
          process.Write(std::string(8 * 1024 * 1024, 'b'), 3s);
        } catch (const std::exception &) {
        }
      });
      entered.get_future().wait();
      expect(pending.wait_for(10ms) == std::future_status::timeout,
             "backpressure fixture did not retain a pending writer");
      const auto start = std::chrono::steady_clock::now();
      expect(process.Write("second writer", 20ms) == 0 &&
                 std::chrono::steady_clock::now() - start < 150ms,
             "a competing writer bypassed its input timeout");
      process.Terminate();
      expect(pending.wait_for(1s) == std::future_status::ready,
             "cancellation did not release the blocked writer");
      pending.get();
    }
    {
      auto request = launch("interrupt");
      request.runtime_limit = 150ms;
      naim::execution::ProcessSession process(request);
      const auto state = process.Wait(3s);
      expect(state.exited && state.output_closed && state.runtime_expired &&
                 state.termination_signal == SIGKILL && !state.exit_code,
             "execution deadline was confused with an observation timeout");
      rejects([&] { process.Write("late input", 0ms); },
              "expired process admitted later input");
    }
    {
      auto request = launch("interactive");
      request.output_path = root / "denied-transport-output";
      int attempts = 0;
      request.transport_factory = [&](const naim::execution::ProcessLaunch &,
                                      naim::execution::ProcessOutputObserver)
          -> std::unique_ptr<naim::execution::ProcessTransport> {
        ++attempts;
        throw std::runtime_error("The admitted Hands provider is unavailable");
      };
      rejects([&] { naim::execution::ProcessSession process(request); },
              "A provider error fell back to native execution");
      expect(attempts == 1 && !std::filesystem::exists(request.output_path),
             "A denied transport opened a local output or retried launch");
      request.transport_factory = [&](const naim::execution::ProcessLaunch &,
                                      naim::execution::ProcessOutputObserver) {
        ++attempts;
        return std::unique_ptr<naim::execution::ProcessTransport>{};
      };
      rejects([&] { naim::execution::ProcessSession process(request); },
              "An empty provider fell back to native execution");
      expect(attempts == 2 && !std::filesystem::exists(request.output_path),
             "An empty transport opened a local output or retried launch");
    }
    auto invalid = launch("interactive");
    {
      auto request = launch("closed-stdio-parent");
      request.arguments.push_back(root.string());
      naim::execution::ProcessSession process(request);
      expect(process.Wait(5s).exit_code == 0,
             "closed standard descriptors corrupted process launch channels");
    }
    invalid.executable = root / "missing";
    rejects([&] { naim::execution::ProcessSession process(invalid); },
            "missing executable was reported as launched");
    invalid = launch("interactive");
    invalid.working_directory = root / "missing-folder";
    rejects([&] { naim::execution::ProcessSession process(invalid); },
            "invalid working directory was accepted");
    invalid = launch("interactive");
    invalid.arguments.push_back(std::string("a\0b", 3));
    rejects([&] { naim::execution::ProcessSession process(invalid); },
            "null argument was silently truncated");
    std::filesystem::remove_all(root);
    std::cout << "native process session checks: " << checks << " PASS\n";
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
}
