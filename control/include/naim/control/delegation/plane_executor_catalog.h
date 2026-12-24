#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "naim/planning/node_selection_config.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// One plane's derivation outcome: the executor profile when the plane
// qualifies, or the stable skip reason when it does not. The reason codes
// are machine-stable (observability; they surface through
// GET /api/v1/delegation/plane-executors without logs).
struct PlaneExecutorCandidate {
  std::string plane_name;
  // True when the plane qualified and `profile` carries its executor.
  bool derived = false;
  // Stable machine code when !derived (empty when derived).
  std::string skip_reason;
  // The resolved gateway endpoint (derived only; empty when skipped).
  std::string endpoint;
  std::string backend;
  std::string model;
  int slots = 0;
  // The executor profile JSON (derived only): the exact manual-profile
  // shape, so the whole downstream pipeline runs unchanged.
  nlohmann::json profile;
};

// Everything the pure derivation core reads. Collect loads it from the
// controller store; tests build it directly.
struct PlaneExecutorInputs {
  std::vector<naim::DesiredState> desired_states;
  std::vector<naim::PlaneRecord> planes;
  std::vector<naim::RegisteredHostRecord> hosts;
  std::vector<naim::HostObservation> observations;
  // The resolved submit allowlist used when the policy carries no explicit
  // list (Collect fills it with the enabled local admin users).
  std::vector<int> allowed_user_ids;
};

// Derives this controller's local task executors from its plane list: every
// eligible plane becomes an executor of the policy operation (llm.generate
// by default) bound to its own gateway runtime — the automatic replacement
// for the administrator-assigned delegate list on the receiving side.
//
// The derivation is a pure, deterministic function of (inputs, policy): the
// same inputs always yield byte-identical profiles, which the capability
// digest depends on (a changed plane -> executor_revoked, never a silent
// swap). No clock, no IO in the pure core.
//
// Eligibility (skip reasons are stable codes):
//   - the plane has an Interaction (gateway) instance with a published port
//     ("no_gateway", "no_published_port");
//   - the gateway endpoint resolves INSIDE this controller's own fleet:
//     loopback/wildcard on the controller-local node, the published host
//     when it is a real address of a registered+connected node, or that
//     node's advertised address when the publish is wildcard
//     ("node_not_connected", "remote_loopback_bound", "node_address_unknown",
//     "address_not_in_fleet");
//   - the plane declares a model ("no_model");
//   - the GPU backend: no GPU evidence (placed GPU instances, desired GPU
//     nodes, node GPU devices) is "cpu"; a GPU plane takes its declared v2
//     backend (runtime.gpu_backend / gpu_backend_by_node), with the nodes'
//     GPU telemetry as the fallback for a missing or invalid declaration;
//     nodes disagreeing are skipped ("unknown_backend", "mixed_backends");
//   - the resolved allowlist is non-empty and bounded ("no_allowed_users",
//     "too_many_allowed_users");
//   - the runtime id stays bounded ("runtime_id_too_long"); more eligible
//     planes than the policy cap are skipped ("too_many_planes").
//
// The derived profile has the exact manual-profile shape (driver http,
// fleet-resolved endpoint, /v1 path, closed input schema with bindings, the
// model pinned inside the request template), so capabilities -> Fits ->
// reserve -> prepare -> execute -> digest all run unchanged. Preparation
// (start_plane of the plane itself) is enabled only when the policy
// configures an executor account; without it a stopped plane simply never
// fits (ready=false, prepare_allowed=false).
class PlaneExecutorCatalog final {
 public:
  // Pure derivation core: (inputs, policy) -> candidates sorted by plane
  // name. Never throws on plane-level anomalies: those become skip reasons.
  static std::vector<PlaneExecutorCandidate> Derive(
      const PlaneExecutorInputs& inputs,
      const naim::PlaneExecutorPolicyConfig& policy);

  // Concrete entry point: loads this controller's own planes, hosts,
  // observations and admin users, then derives.
  std::vector<PlaneExecutorCandidate> Collect(
      naim::ControllerStore& store) const;

  // The derived executor profiles only (the consumer merges the manual
  // registry behind them: a manual profile with the same runtime id wins).
  std::vector<nlohmann::json> Profiles(naim::ControllerStore& store) const;

  void SetPolicy(naim::PlaneExecutorPolicyConfig policy) {
    policy_ = std::move(policy);
  }

  const naim::PlaneExecutorPolicyConfig& policy() const { return policy_; }

 private:
  naim::PlaneExecutorPolicyConfig policy_;
};

}  // namespace naim::controller