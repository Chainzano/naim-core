#pragma once

#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>

#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/app/hostd_local_runtime_state_support.h"
#include "naim/host/app/hostd_local_state_path_support.h"
#include "naim/host/app/hostd_local_state_repository.h"
#include "naim/host/app/hostd_runtime_telemetry_support.h"

namespace naim::hostd {

// The state of the planes on this computer as data. The commands that show it
// as text are in HostdDesiredStateDisplaySupport.
class NodeStateReader final {
 public:
  NodeStateReader(std::string node_name, std::string state_root);
  NodeStateReader(const NodeStateReader&) = delete;
  NodeStateReader& operator=(const NodeStateReader&) = delete;

  // The state that the node has, without the tokens of the planes. "state" is null
  // without one.
  nlohmann::json Applied() const;
  // "runtime_status" is null without a running plane.
  nlohmann::json Runtime() const;
  // The work that makes the state of the database of a control node. Throws
  // without such a state.
  nlohmann::json Plan(const std::string& db_path,
                      const std::string& artifacts_root,
                      const std::string& storage_root,
                      const std::optional<std::string>& runtime_root) const;

 private:
  const std::string node_name_;
  const std::string state_root_;
  const HostdDesiredStatePathSupport path_support_{};
  const HostdRuntimeTelemetrySupport telemetry_support_{};
  const HostdLocalStatePathSupport state_path_support_{};
  const HostdLocalStateRepository repository_;
  const HostdLocalRuntimeStateSupport runtime_support_;
};

}  // namespace naim::hostd
