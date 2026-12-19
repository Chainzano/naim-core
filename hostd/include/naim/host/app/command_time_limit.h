#pragma once

#include <chrono>
#include <string>

namespace naim::hostd {

// While this object lives, the commands of this thread that
// HostdCommandSupport runs end together in the given time. A command that does
// not answer then gives an exception, and not an empty output that looks like a
// result. Not more than one object can live in a thread.
class CommandTimeLimit final {
 public:
  explicit CommandTimeLimit(std::chrono::seconds time);
  ~CommandTimeLimit();
  CommandTimeLimit(const CommandTimeLimit&) = delete;
  CommandTimeLimit& operator=(const CommandTimeLimit&) = delete;

  // Gives the command with the rest of the time as its limit.
  static std::string Apply(const std::string& command);
  // Throws if the time is over. A caller that ignores the error of one command
  // uses it before it uses the results.
  static void Check();
};

}  // namespace naim::hostd
