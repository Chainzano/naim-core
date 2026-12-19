#pragma once

#include <string_view>

namespace naim {

// The program that does the work of a node: naim-hostd with naim-node, or
// naim-cli. The name is also the name of its image in a release manifest.
struct NodeProgram final {
  static constexpr std::string_view kHostd = "hostd";
  static constexpr std::string_view kNaimCli = "naim-cli";
};

}  // namespace naim
