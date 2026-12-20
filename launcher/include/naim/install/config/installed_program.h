#pragma once

namespace naim::launcher {

// The program that the services of a node start.
enum class InstalledProgram {
  // "naim-cli node run". It reads the configuration file of the node.
  kNaimCli,
};

}  // namespace naim::launcher
