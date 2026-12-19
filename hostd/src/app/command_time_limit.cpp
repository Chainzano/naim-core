#include "naim/host/app/command_time_limit.h"

#include <optional>
#include <stdexcept>

#include "naim/host/app/hostd_command_support.h"

namespace naim::hostd {
namespace {

thread_local std::optional<std::chrono::steady_clock::time_point> end_time;

}  // namespace

CommandTimeLimit::CommandTimeLimit(const std::chrono::seconds time) {
  end_time = std::chrono::steady_clock::now() + time;
}

CommandTimeLimit::~CommandTimeLimit() { end_time.reset(); }

std::string CommandTimeLimit::Apply(const std::string& command) {
  if (!end_time) {
    return command;
  }
  Check();
  const auto rest = std::chrono::duration<double>(*end_time - std::chrono::steady_clock::now());
  return "timeout --kill-after=5 " + std::to_string(rest.count()) + " sh -c " +
         HostdCommandSupport().ShellQuote(command);
}

void CommandTimeLimit::Check() {
  if (end_time && std::chrono::steady_clock::now() >= *end_time) {
    throw std::runtime_error("the commands of the node did not end in time");
  }
}

}  // namespace naim::hostd
