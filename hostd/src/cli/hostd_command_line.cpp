#include "naim/host/cli/hostd_command_line.h"

#include <stdexcept>

namespace naim::hostd {

ComposeMode HostdCommandLine::ResolveComposeMode(
    const std::optional<std::string>& compose_mode_arg) {
  if (!compose_mode_arg.has_value() || *compose_mode_arg == "skip") {
    return ComposeMode::Skip;
  }
  if (*compose_mode_arg == "exec") {
    return ComposeMode::Exec;
  }
  throw std::runtime_error("unsupported compose mode '" + *compose_mode_arg + "'");
}

}  // namespace naim::hostd
