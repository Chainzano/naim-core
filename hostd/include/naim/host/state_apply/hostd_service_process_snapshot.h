#pragma once

#include <map>
#include <optional>
#include <string>

#include "naim/state/models.h"

namespace naim::hostd {

// Captured from the applied plan before an eviction changes that plan. Unknown
// retry victims retain scope, but have no guessed role or child PID authority.
struct HostdServiceProcessSnapshot {
  std::string plane_name;
  std::string node_name;
  std::map<std::string, std::optional<InstanceRole>> roles;
  std::map<std::string, int> pids;
};

}  // namespace naim::hostd
