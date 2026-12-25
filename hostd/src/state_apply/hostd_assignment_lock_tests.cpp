#include "naim/host/state_apply/hostd_assignment_lock.h"

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

#if !defined(_WIN32)
bool ChildCanAcquire(const std::string& root, const std::string& node) {
  const pid_t pid = ::fork();
  if (pid < 0) {
    throw std::runtime_error("fork failed");
  }
  if (pid == 0) {
    const auto lock = naim::hostd::HostdAssignmentLock::TryAcquire(root, node);
    _exit(lock.has_value() ? 0 : 2);
  }
  int status = 0;
  Expect(::waitpid(pid, &status, 0) == pid, "waitpid failed");
  Expect(WIFEXITED(status), "child did not exit cleanly");
  const int result = WEXITSTATUS(status);
  Expect(result == 0 || result == 2, "child could not check the lock");
  return result == 0;
}
#endif

}  // namespace

int hostd_assignment_lock_tests() {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root =
    fs::temp_directory_path() / ("naim-hostd-assignment-lock-tests-" + std::to_string(suffix));
  std::error_code error;
  fs::remove_all(root, error);
  fs::create_directories(root);

  {
    const auto lock = naim::hostd::HostdAssignmentLock::TryAcquire(root.string(), "node-a");
    Expect(lock && lock->acquired(), "parent should acquire node lock");
    Expect(!naim::hostd::HostdAssignmentLock::TryAcquire(root.string(), "node-a"),
           "second handle should not acquire the same node lock");
#if !defined(_WIN32)
    Expect(!ChildCanAcquire(root.string(), "node-a"),
           "child should not acquire node lock while parent holds it");
#endif
  }

  Expect(naim::hostd::HostdAssignmentLock::TryAcquire(root.string(), "node-a").has_value(),
         "node lock should be available after release");
#if !defined(_WIN32)
  Expect(ChildCanAcquire(root.string(), "node-a"),
         "child should acquire node lock after parent releases it");
#endif

  fs::remove_all(root, error);
  if (error) {
    std::cerr << "cleanup warning: " << error.message() << "\n";
  }
  std::cout << "hostd assignment lock tests passed\n";
  return 0;
}
