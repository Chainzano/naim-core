#include <stdexcept>
#include <string>
#include <vector>

#include "naim/planning/execution_plan.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::vector<naim::HostOperation> PlanDiskChange(
    int current_size_gb,
    int desired_size_gb,
    const std::string& desired_path = "/disks/shared") {
  naim::DesiredState current;
  current.plane_name = "sample";
  current.nodes.push_back({.name = "gpu-node"});
  current.disks.push_back({
      .name = "shared",
      .kind = naim::DiskKind::PlaneShared,
      .plane_name = "sample",
      .node_name = "gpu-node",
      .host_path = "/disks/shared",
      .container_path = "/naim/shared",
      .size_gb = current_size_gb,
  });

  naim::DesiredState desired = current;
  desired.disks.front().size_gb = desired_size_gb;
  desired.disks.front().host_path = desired_path;
  const auto plans = naim::BuildNodeExecutionPlans(current, desired, "/artifacts");
  Expect(plans.size() == 1, "a disk change should produce one node plan");
  return plans.front().operations;
}

}  // namespace

int execution_plan_tests() {
  const auto growth = PlanDiskChange(32, 64);
  Expect(
      growth.size() == 1 && growth.front().kind == naim::HostOperationKind::EnsureDisk,
      "growing a disk must keep its existing image");

  const auto shrink = PlanDiskChange(64, 32);
  Expect(
      shrink.size() == 1 && shrink.front().kind == naim::HostOperationKind::EnsureDisk,
      "a smaller requested size must not delete the existing image");

  const auto path_change = PlanDiskChange(32, 64, "/disks/other");
  Expect(
      path_change.size() == 2 &&
          path_change[0].kind == naim::HostOperationKind::RemoveDisk &&
          path_change[1].kind == naim::HostOperationKind::EnsureDisk,
      "a changed disk path still needs replacement");
  return 0;
}
