#pragma once

#include <optional>
#include <string>

namespace naim::hostd {

enum class ComposeMode {
  Skip,
  Exec,
};

// The text of a compose mode: an option of a program or a value of the
// configuration file.
class HostdCommandLine final {
 public:
  // "skip", "exec" or no value (Skip). Throws for another text.
  static ComposeMode ResolveComposeMode(
      const std::optional<std::string>& compose_mode_arg);
};

}  // namespace naim::hostd
