#pragma once

#include <chrono>
#include <filesystem>
#include <stop_token>

#include "naim/core/node_program.h"
#include "naim/host/app/hostd_composition_root.h"
#include "naim/host/app/hostd_host_state_restore_support.h"
#include "naim/host/config/node_config_loader.h"

namespace naim::hostd {

// The program of a node with the role compute or storage. It does the work that
// the control node assigns, reports the state of the node and keeps its disks
// and network guards.
class NodeAgent final {
 public:
  // Throws if the configuration is not complete.
  explicit NodeAgent(NaimNodeConfig node);

  // Works until the stop. An assignment is not interrupted: it can continue for
  // hours after the stop. Throws if another agent works for this node.
  void Run(std::stop_token stop);

 private:
  // Gives false if there was an error. The agent writes the error and
  // continues.
  template <typename Step>
  static bool Try(const char* name, const Step& step);

  bool Report() const;
  void RepeatReport(std::stop_token stop, bool reported) const;
  bool Restore(HostStateRestorePhase phase) const;
  bool TrimDisks() const;
  void DoAssignments() const;

  NaimNodeConfig node_;
  // The assignment for an update of this program writes this file.
  std::filesystem::path update_marker_;
  HostdCompositionRoot services_{naim::NodeProgram::kNaimCli};
};

}  // namespace naim::hostd
