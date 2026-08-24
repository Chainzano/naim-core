#pragma once

#include <chrono>
#include <string>
#include <vector>

namespace naim::launcher {

class ProcessRunner {
 public:
  static constexpr int kTimeoutExitCode = 124;

  bool CommandExists(const std::string& command) const;
  int RunShellCommand(const std::string& command) const;
  std::string CaptureShellOutput(const std::string& command) const;
  int RunCommand(const std::vector<std::string>& args) const;
  int RunCommand(
      const std::vector<std::string>& args,
      std::chrono::milliseconds timeout) const;
  int SpawnCommand(const std::vector<std::string>& args) const;
};

}  // namespace naim::launcher
