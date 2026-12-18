#include "naim/install/run/launcher_runtime_lock.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

void Expect(const bool condition, const std::string &message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

} // namespace

int launcher_runtime_lock_tests() {
  const auto suffix =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-launcher-runtime-lock-tests-" + std::to_string(suffix));
  const auto lock_path = root / "node-a" / "hostd-supervisor.lock";
  std::filesystem::create_directories(root);

  {
    const auto first =
        naim::launcher::LauncherRuntimeLock::TryAcquire(lock_path);
    Expect(first.has_value(), "first runtime lock should be acquired");
    const auto second =
        naim::launcher::LauncherRuntimeLock::TryAcquire(lock_path);
    Expect(!second.has_value(), "second runtime lock should be rejected");

#if !defined(_WIN32)
    const pid_t pid = ::fork();
    if (pid < 0) {
      throw std::runtime_error("fork failed");
    }
    if (pid == 0) {
      const auto child =
          naim::launcher::LauncherRuntimeLock::TryAcquire(lock_path);
      _exit(child.has_value() ? 2 : 0);
    }
    int status = 0;
    Expect(::waitpid(pid, &status, 0) == pid, "waitpid failed");
    Expect(WIFEXITED(status) && WEXITSTATUS(status) == 0,
           "child process should not acquire an active runtime lock");
#endif
  }

  const auto after_release =
      naim::launcher::LauncherRuntimeLock::TryAcquire(lock_path);
  Expect(after_release.has_value(),
         "runtime lock should be available after owner exit");

  std::error_code error;
  std::filesystem::remove_all(root, error);
  std::cout << "launcher runtime lock tests passed\n";
  return 0;
}
