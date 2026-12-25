#include "naim/runtime/browsing/process_support.h"

#include <array>
#include <cstdlib>
#include <stdexcept>
#include <vector>

#ifdef _WIN32
#include <reproc++/run.hpp>

#include "naim/core/platform_compat.h"

namespace naim::browsing {

CommandResult RunCommandCapture(const CommandRequest& request) {
  if (request.args.empty()) {
    throw std::invalid_argument("command args must not be empty");
  }
  auto args = request.args;
  // Resolve the system tool without searching the working directory or PATH.
  if (args.front() == "/usr/bin/curl") {
    std::array<char, MAX_PATH> system{};
    const auto size = GetSystemDirectoryA(system.data(), static_cast<UINT>(system.size()));
    if (size == 0 || size >= system.size()) {
      throw std::runtime_error("Cannot locate the Windows system directory");
    }
    args.front() = std::string(system.data(), size) + "\\curl.exe";
    for (std::size_t i = 1; i < args.size(); ++i) {
      if (args[i - 1] == "-o" && args[i] == "/dev/null") {
        args[i] = "NUL";
      }
    }
  } else if (args.front() == "/usr/bin/timeout") {
    // The optional search helper runs in the Linux web gateway image.
    return {127, {}};
  }
  // reproc 14 drops empty arguments on Windows. Do not shift option values.
  for (const auto& argument : args) {
    if (argument.empty() || argument.find('\0') != std::string::npos) {
      throw std::invalid_argument("Invalid Windows command argument");
    }
  }
  reproc::options options;
  options.env.behavior = request.clear_environment ? reproc::env::empty : reproc::env::extend;
  options.env.extra = request.environment;
  options.redirect.in.type = reproc::redirect::discard;
  options.redirect.err.type = request.merge_stderr_into_stdout
                                  ? reproc::redirect::stdout_
                                  : reproc::redirect::discard;
  const auto directory = request.working_directory.value_or(std::filesystem::path{}).string();
  if (request.working_directory) {
    options.working_directory = directory.c_str();
  }
  CommandResult result;
  const auto [code, error] = reproc::run(args, options, reproc::sink::string(result.output),
                                         reproc::sink::null);
  if (error) {
    throw std::system_error(error, "Cannot run the browsing command");
  }
  result.exit_code = code;
  return result;
}

}  // namespace naim::browsing
#else
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
extern char** environ;
#endif

namespace naim::browsing {

namespace {

void ClearProcessEnvironment() {
#if defined(__APPLE__)
  ::environ = nullptr;
#else
  clearenv();
#endif
}

}  // namespace

CommandResult RunCommandCapture(const CommandRequest& request) {
  if (request.args.empty()) {
    throw std::invalid_argument("command args must not be empty");
  }

  int pipe_fds[2];
  if (pipe(pipe_fds) != 0) {
    throw std::runtime_error("pipe failed");
  }

  const pid_t pid = fork();
  if (pid < 0) {
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    throw std::runtime_error("fork failed");
  }

  if (pid == 0) {
    close(pipe_fds[0]);
    dup2(pipe_fds[1], STDOUT_FILENO);
    if (request.merge_stderr_into_stdout) {
      dup2(pipe_fds[1], STDERR_FILENO);
    } else {
      const int dev_null = open("/dev/null", O_WRONLY);
      if (dev_null >= 0) {
        dup2(dev_null, STDERR_FILENO);
        close(dev_null);
      }
    }
    close(pipe_fds[1]);

    if (request.clear_environment) {
      ClearProcessEnvironment();
    }

    for (const auto& [key, value] : request.environment) {
      setenv(key.c_str(), value.c_str(), 1);
    }

    if (request.working_directory.has_value() &&
        chdir(request.working_directory->c_str()) != 0) {
      _exit(125);
    }

    std::vector<char*> argv;
    argv.reserve(request.args.size() + 1);
    for (const auto& arg : request.args) {
      argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    if (request.args.front().find('/') != std::string::npos) {
      execv(argv[0], argv.data());
    } else {
      execvp(argv[0], argv.data());
    }
    _exit(127);
  }

  close(pipe_fds[1]);
  CommandResult result;
  std::array<char, 4096> buffer{};
  while (true) {
    const ssize_t read_count = read(pipe_fds[0], buffer.data(), buffer.size());
    if (read_count <= 0) {
      break;
    }
    result.output.append(buffer.data(), static_cast<std::size_t>(read_count));
  }
  close(pipe_fds[0]);

  int status = 0;
  waitpid(pid, &status, 0);
  if (WIFEXITED(status)) {
    result.exit_code = WEXITSTATUS(status);
  } else {
    result.exit_code = 1;
  }
  return result;
}

}  // namespace naim::browsing
#endif
