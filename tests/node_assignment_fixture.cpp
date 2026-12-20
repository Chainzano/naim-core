#include <exception>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

#include "naim/core/node_program.h"
#include "naim/host/app/hostd_composition_root.h"
#include "naim/host/state_apply/hostd_assignment_service.h"

// The node agent of the library for a test that needs a process: it does the
// next assignment of the node in a database.
int main(int argc, char** argv) {
  try {
    if (argc != 5) {
      throw std::runtime_error("use: <database> <node> <storage root> <state root>");
    }
    const naim::hostd::HostdCompositionRoot services(naim::NodeProgram::kNaimCli);
    services.assignments().ApplyNextAssignment(
        argv[1], std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt,
        std::nullopt, argv[2], argv[3], std::nullopt, argv[4], naim::hostd::ComposeMode::Skip);
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << "\n";
    return 1;
  }
}
