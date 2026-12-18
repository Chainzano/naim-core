#include "naim/install/platform/process_runner.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "naim/core/platform_compat.h"

namespace naim::launcher {
namespace {

std::string ShellEscape(const std::string& value) {
  std::string escaped = "'";
  for (const char ch : value) {
    if (ch == '\'') {
      escaped += "'\"'\"'";
    } else {
      escaped += ch;
    }
  }
  escaped += "'";
  return escaped;
}

#if !defined(_WIN32)
int ExitCodeFromWaitStatus(const int status) {
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  if (WIFSIGNALED(status)) {
    return 128 + WTERMSIG(status);
  }
  return 1;
}
#endif

}  // namespace

bool ProcessRunner::CommandExists(const std::string& command) const {
#if defined(_WIN32)
  const std::string probe = "where " + command + " >NUL 2>NUL";
#else
  const std::string probe = "command -v " + ShellEscape(command) + " >/dev/null 2>&1";
#endif
  return std::system(probe.c_str()) == 0;
}

int ProcessRunner::RunShellCommand(const std::string& command) const {
  return std::system(command.c_str());
}

std::string ProcessRunner::CaptureShellOutput(const std::string& command) const {
  FILE* pipe = naim::platform::OpenPipe(command.c_str(), "r");
  if (pipe == nullptr) {
    return "";
  }
  std::array<char, 256> buffer{};
  std::string output;
  while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) {
    output += buffer.data();
  }
  naim::platform::ClosePipe(pipe);
  return output;
}

int ProcessRunner::RunCommand(const std::vector<std::string>& args, bool debug) const {
  if (args.empty()) {
    return 1;
  }

  if (debug) {
    std::cout  << "Execut process: " << std::endl;
    for (const auto & str : args) {
      std::cout  << " " << str;
    }
    std::cout << std::endl;

  }

  std::vector<const char*> raw_args;
  raw_args.reserve(args.size() + 1);
  for (const std::string& arg : args) {
    raw_args.push_back(arg.c_str());
  }
  raw_args.push_back(nullptr);

#if defined(_WIN32)
  const intptr_t exit_code = _spawnv(_P_WAIT, raw_args.front(), raw_args.data());
  if (exit_code == -1) {
    throw std::runtime_error("_spawnv failed");
  }
  return static_cast<int>(exit_code);
#else
  pid_t pid = fork();
  if (pid < 0) {
    throw std::runtime_error("fork failed");
  }
  if (pid == 0) {
    std::vector<char*> exec_args;
    exec_args.reserve(args.size() + 1);
    for (const std::string& arg : args) {
      exec_args.push_back(const_cast<char*>(arg.c_str()));
    }
    exec_args.push_back(nullptr);
    execv(exec_args.front(), exec_args.data());
    std::perror("execv");
    _exit(127);
  }

  int status = 0;
  if (waitpid(pid, &status, 0) < 0) {
    throw std::runtime_error("waitpid failed");
  }
  return ExitCodeFromWaitStatus(status);
#endif
}

int ProcessRunner::RunCommand(
    const std::vector<std::string>& args,
    const std::chrono::milliseconds timeout) const {
  if (timeout.count() <= 0) {
    return RunCommand(args);
  }
  if (args.empty()) {
    return 1;
  }

  std::vector<const char*> raw_args;
  raw_args.reserve(args.size() + 1);
  for (const std::string& arg : args) {
    raw_args.push_back(arg.c_str());
  }
  raw_args.push_back(nullptr);

#if defined(_WIN32)
  const intptr_t process =
      _spawnv(_P_NOWAIT, raw_args.front(), raw_args.data());
  if (process == -1) {
    throw std::runtime_error("_spawnv failed");
  }
  const auto process_handle = reinterpret_cast<HANDLE>(process);
  const auto timeout_ms = static_cast<DWORD>(std::min<int64_t>(
      timeout.count(),
      static_cast<int64_t>(INFINITE - 1)));
  const DWORD wait_result = WaitForSingleObject(process_handle, timeout_ms);
  if (wait_result == WAIT_TIMEOUT) {
    TerminateProcess(process_handle, kTimeoutExitCode);
    WaitForSingleObject(process_handle, INFINITE);
    CloseHandle(process_handle);
    return kTimeoutExitCode;
  }
  if (wait_result != WAIT_OBJECT_0) {
    CloseHandle(process_handle);
    throw std::runtime_error("WaitForSingleObject failed");
  }
  DWORD exit_code = 1;
  if (GetExitCodeProcess(process_handle, &exit_code) == 0) {
    CloseHandle(process_handle);
    throw std::runtime_error("GetExitCodeProcess failed");
  }
  CloseHandle(process_handle);
  return static_cast<int>(exit_code);
#else
  const pid_t pid = fork();
  if (pid < 0) {
    throw std::runtime_error("fork failed");
  }
  if (pid == 0) {
    std::vector<char*> exec_args;
    exec_args.reserve(args.size() + 1);
    for (const std::string& arg : args) {
      exec_args.push_back(const_cast<char*>(arg.c_str()));
    }
    exec_args.push_back(nullptr);
    execv(exec_args.front(), exec_args.data());
    std::perror("execv");
    _exit(127);
  }

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  int status = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    const pid_t wait_result = waitpid(pid, &status, WNOHANG);
    if (wait_result == pid) {
      return ExitCodeFromWaitStatus(status);
    }
    if (wait_result < 0 && errno != EINTR) {
      throw std::runtime_error("waitpid failed");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }

  const pid_t final_wait_result = waitpid(pid, &status, WNOHANG);
  if (final_wait_result == pid) {
    return ExitCodeFromWaitStatus(status);
  }
  if (final_wait_result < 0 && errno != EINTR) {
    throw std::runtime_error("waitpid failed");
  }
  kill(pid, SIGTERM);
  const auto terminate_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (std::chrono::steady_clock::now() < terminate_deadline) {
    const pid_t wait_result = waitpid(pid, &status, WNOHANG);
    if (wait_result == pid) {
      return kTimeoutExitCode;
    }
    if (wait_result < 0 && errno != EINTR) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  kill(pid, SIGKILL);
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return kTimeoutExitCode;
#endif
}

int ProcessRunner::SpawnCommand(const std::vector<std::string>& args, bool debug) const {
  if (args.empty()) {
    throw std::runtime_error("cannot spawn empty command");
  }

  if (debug) {
    std::cout << "SpawnCommand : ";
    for (std::size_t index = 0; index < args.size(); ++index) {
      if (index != 0) std::cout << ' ';
      std::cout << args[index];
    }
  }

  std::vector<const char*> raw_args;
  raw_args.reserve(args.size() + 1);
  for (const std::string& arg : args) {
    raw_args.push_back(arg.c_str());
  }
  raw_args.push_back(nullptr);

#if defined(_WIN32)
  const intptr_t pid = _spawnv(_P_NOWAIT, raw_args.front(), raw_args.data());
  if (pid == -1) {
    throw std::runtime_error("_spawnv failed");
  }
  return static_cast<int>(pid);
#else
  pid_t pid = fork();
  if (pid < 0) {
    throw std::runtime_error("fork failed");
  }
  if (pid == 0) {
    std::vector<char*> exec_args;
    exec_args.reserve(args.size() + 1);
    for (const std::string& arg : args) {
      exec_args.push_back(const_cast<char*>(arg.c_str()));
    }
    exec_args.push_back(nullptr);
    execv(exec_args.front(), exec_args.data());
    std::perror("execv");
    _exit(127);
  }
  return static_cast<int>(pid);
#endif
}

}  // namespace naim::launcher
