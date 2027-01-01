#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "naim/control/infra/controller_runtime_support_service.h"
#include "naim/planning/node_freshness.h"
#include "naim/planning/node_selection.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using PlacementGpuKey = std::pair<std::string, std::string>;

struct PlacementGpu {
  std::string backend;
  std::string source;
  int total_mb;
  int free_mb;
  std::optional<int> utilization_pct;
  std::int64_t observed_at_ms;
};

struct PlacementGpuInventory {
  std::map<PlacementGpuKey, PlacementGpu> devices;
  std::map<std::string, std::string> rejections;
  std::set<std::string> connected_hosts;
  std::int64_t collected_at_ms = 0;
};

// One local node as seen by the selector. The producer fills this from the
// controller's own mechanisms. There are two producers today:
//   - the live telemetry path (telemetry streaming consumers):
//     workload = TelemetryLiveStore::BuildNodeWorkload(node_name),
//     observed_at_ms from the frame's sampled_at;
//   - the placement flow (SelectHost below): workload built from the
//     allocation ledger + observed GPU VRAM headroom, observed_at_ms from
//     the host observation heartbeat.
// In both:
//   observed_at_ms = Unix millis of the telemetry the workload was built
//                   from; 0 means not freshness-classifiable;
//   availability   = the node's RESOLVED availability: the scheduler's
//                   override model (NodeAvailability, with Draining)
//                   combined with the host registry session/heartbeat
//                   state (session lost or node down -> Unavailable).
// The selector itself never reads a registry or a clock in its pure core.
struct LocalNodeInput {
  std::string node_name;
  naim::HostTotalTelemetryFrame workload;
  std::int64_t observed_at_ms = 0;
  naim::NodeAvailability availability = naim::NodeAvailability::Active;
};

// Maps the controller's availability model onto the selector contract.
naim::NodeSelectionAvailability MapNodeAvailability(
    naim::NodeAvailability availability);

// Local (single-controller) INodeSelector: the least-loaded eligible node
// policy (task 05 reference policy) over the controller's own data.
//
// The pure core (contract, tasks 05/06):
//   BuildNodeStates is a pure producer step: (inputs, now_ms) -> contract
//   states. It normalizes each workload (ToNodeLoadSnapshot: clamp to [0,1],
//   non-finite -> 0 "no data"), classifies freshness at now_ms (a node whose
//   telemetry is missing, unclassifiable, or older than max_age_ms is stale
//   — missing data is never treated as "free"), and maps availability onto
//   the contract (Active -> kAvailable, Draining -> kDraining,
//   Unavailable -> kUnavailable).
//   Select(request, states) is the pure contract entry point and is exactly
//   the reference least-loaded policy: ascending dominant load, then min
//   load, then node name. Draining, unavailable and stale nodes are never
//   selected; the result carries the full ranked reason payload.
//
// The concrete controller-facing entry point (task 07 in-process hand-off):
//   SelectHost does all the work itself — it loads host observations and
//   availability overrides from the controller store, rebuilds the
//   allocation ledger from the desired state, computes each host's load,
//   and runs the pure core. It may read a clock; the pure core may not.
class TelemetryLiveStore;

class LocalNodeSelector final : public naim::INodeSelector {
 public:
  // max_age_ms matches the delegation observed_at window by default (60 s).
  explicit LocalNodeSelector(std::int64_t max_age_ms = 60000,
                             const TelemetryLiveStore* telemetry = nullptr);

  std::vector<naim::NodeState> BuildNodeStates(
      const std::vector<LocalNodeInput>& inputs, std::int64_t now_ms) const;

  naim::NodeSelectionResult Select(const naim::NodeSelectionRequest& request,
                                   const std::vector<naim::NodeState>& states)
      const override;

  // Concrete entry point for the placement flow: picks the best physical
  // host (terminology: the selector's abstract "node" is a physical host
  // here; "node" is reserved for the future controller-hierarchy level)
  // for the given worker, using only the controller store + the desired
  // state. Returns the selected host name, or nullopt when no host is
  // eligible (all stale / unavailable / draining / capability mismatch).
  // Which GPU on the selected host fits the worker is decided by the
  // caller's local logic (the INodeSelector hand-off rule).
  std::optional<std::string> SelectHost(naim::ControllerStore& store,
                                        const naim::DesiredState& desired_state,
                                        const naim::InstanceSpec& worker) const;
  std::optional<std::string> SelectHost(const PlacementGpuInventory& inventory,
                                        const naim::DesiredState& desired_state,
                                        const naim::InstanceSpec& worker) const;
  PlacementGpuInventory CollectGpuInventory(naim::ControllerStore& store,
                                             const naim::DesiredState& desired_state) const;

 private:
  std::vector<LocalNodeInput> BuildLocalInputs(
      const PlacementGpuInventory& inventory,
      const naim::DesiredState& desired_state,
      const naim::InstanceSpec& worker) const;

  const TelemetryLiveStore* telemetry_;
  naim::NodeFreshnessPolicy freshness_policy_;
  ControllerRuntimeSupportService runtime_support_;
};

}  // namespace naim::controller
