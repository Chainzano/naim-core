#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/install/platform/process_runner.h"

namespace {

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void TestTimedCommandStopsAfterDeadline() {
#if defined(_WIN32)
  return;
#else
  const std::vector<std::string> command = {"/bin/sleep", "5"};
  const naim::launcher::ProcessRunner runner;
  const auto started_at = std::chrono::steady_clock::now();
  const int exit_code =
      runner.RunCommand(command, std::chrono::milliseconds(100));
  const auto elapsed = std::chrono::steady_clock::now() - started_at;

  Expect(
      exit_code == naim::launcher::ProcessRunner::kTimeoutExitCode,
      "timed command should return the timeout exit code");
  Expect(
      elapsed < std::chrono::seconds(2),
      "timed command should stop near its deadline");
#endif
}

}  // namespace

int process_runner_tests() {
  TestTimedCommandStopsAfterDeadline();
  std::cout << "process runner tests passed\n";
  return 0;
}
