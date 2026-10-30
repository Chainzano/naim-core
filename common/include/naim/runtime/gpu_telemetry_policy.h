#pragma once

#include <algorithm>
#include <string>

#include "naim/state/models.h"

namespace naim {

inline bool GpuTelemetryExpected(const DesiredState &state,
                                 const std::string &node_name) {
  const auto node = std::find_if(
      state.nodes.begin(), state.nodes.end(),
      [&](const NodeInventory &item) { return item.name == node_name; });
  if (node == state.nodes.end() || !node->gpu_devices.empty()) {
    return true;
  }
  return std::any_of(state.instances.begin(), state.instances.end(),
                     [&](const InstanceSpec &instance) {
                       return instance.node_name == node_name &&
                              instance.gpu_device.has_value();
                     }) ||
         std::any_of(state.worker_group.members.begin(),
                     state.worker_group.members.end(),
                     [&](const WorkerGroupMemberSpec &worker) {
                       return worker.enabled && worker.node_name == node_name &&
                              !worker.gpu_device.empty();
                     });
}

} // namespace naim
