#pragma once

#include <string_view>

namespace naim {

// The program that does the work of a node. The name is also the name of its
// image in a release manifest.
struct NodeProgram final {
  // Removed. A release has no image for a node that still runs it.
  static constexpr std::string_view kHostd = "hostd";
  static constexpr std::string_view kNaimCli = "naim-cli";
};

}  // namespace naim
