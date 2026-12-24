// Plane-derived local executor catalog tests: the derivation matrix
// (eligibility, fleet endpoint resolution, backend, memory, slots,
// allowlist, prepare), the digest stability, and the store entry point.
#include "naim/control/delegation/plane_executor_catalog.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"

namespace {

using Json = nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition)
    throw std::runtime_error(message);
}

std::string MakeTempDbPath(const std::string& name) {
  const auto directory =
      std::filesystem::temp_directory_path() / "naim-plane-executor-catalog";
  std::filesystem::create_directories(directory);
  return (directory / ("catalog-" + name + ".sqlite")).string();
}

// --- fixtures -----------------------------------------------------------

naim::DesiredState MakePlaneState(const std::string& name,
                                  const std::string& node_name,
                                  const std::string& host_ip, int host_port,
                                  bool with_gateway = true,
                                  bool with_model = true,
                                  bool with_gpu = true) {
  naim::DesiredState state;
  state.plane_name = name;
  state.plane_shared_disk_name = name + "-shared";
  state.control_root = "/tmp/naim/control";
  state.plane_mode = naim::PlaneMode::Llm;
  if (with_model) {
    naim::BootstrapModelSpec model;
    model.model_id = name + "-model-id";
    model.served_model_name = name + "-served";
    state.bootstrap_model = model;
  }
  naim::NodeInventory node;
  node.name = node_name;
  node.platform = "linux/amd64";
  node.execution_mode = naim::HostExecutionMode::Mixed;
  if (with_gpu) {
    node.gpu_devices = {"0"};
    node.gpu_memory_mb = {{"0", 24576}};
  }
  state.nodes.push_back(node);
  {
    // The inference replica: the slots counter's unit. Canonical infer
    // replicas carry no gpu_device (the v2 projection re-expands them
    // without it).
    naim::InstanceSpec infer;
    infer.name = "infer-" + name;
    infer.role = naim::InstanceRole::Infer;
    infer.plane_name = name;
    infer.node_name = node_name;
    state.instances.push_back(infer);
  }
  if (with_gpu) {
    // The canonical GPU carrier is the Worker instance: the v2 projection
    // keeps the worker's gpu_device across the store round trip. The v2
    // contract requires gpu_fraction in (0, 1].
    naim::InstanceSpec worker;
    worker.name = "worker-" + name;
    worker.role = naim::InstanceRole::Worker;
    worker.plane_name = name;
    worker.node_name = node_name;
    worker.gpu_device = "0";
    worker.gpu_fraction = 1.0;
    state.instances.push_back(worker);
  }
  if (with_gateway) {
    naim::InstanceSpec interaction;
    interaction.name = "interaction-" + name;
    interaction.role = naim::InstanceRole::Interaction;
    interaction.plane_name = name;
    interaction.node_name = node_name;
    if (host_port > 0)
      interaction.published_ports.push_back(
          naim::PublishedPort{host_ip, host_port, 18110});
    state.instances.push_back(interaction);
  }
  return state;
}

naim::PlaneRecord MakePlaneRow(const std::string& name,
                               const std::string& state_value) {
  naim::PlaneRecord record;
  record.name = name;
  record.state = state_value;
  return record;
}

naim::RegisteredHostRecord MakeHost(const std::string& name,
                                    const std::string& advertised,
                                    const std::string& session = "connected") {
  naim::RegisteredHostRecord host;
  host.node_name = name;
  host.advertised_address = advertised;
  host.registration_state = "registered";
  host.session_state = session;
  return host;
}

naim::HostObservation MakeGpuObservation(const std::string& node_name,
                                         const std::string& backend) {
  naim::HostObservation observation;
  observation.node_name = node_name;
  observation.status = naim::HostObservationStatus::Applied;
  observation.heartbeat_at = "2026-12-17T00:00:00Z";
  naim::GpuTelemetrySnapshot telemetry;
  telemetry.source = "test";
  telemetry.backend = backend;
  telemetry.collected_at = observation.heartbeat_at;
  naim::GpuDeviceTelemetry device;
  device.gpu_device = "0";
  device.total_vram_mb = 24576;
  telemetry.devices.push_back(device);
  observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(telemetry);
  return observation;
}

// One plane, its row, the resolved admin users; hosts/observations empty by
// default.
naim::controller::PlaneExecutorInputs SinglePlaneInputs(
    const naim::DesiredState& state,
    const std::vector<naim::RegisteredHostRecord>& hosts = {},
    const std::vector<naim::HostObservation>& observations = {}) {
  naim::controller::PlaneExecutorInputs inputs;
  inputs.desired_states = {state};
  inputs.planes = {MakePlaneRow(state.plane_name, "running")};
  inputs.hosts = hosts;
  inputs.observations = observations;
  inputs.allowed_user_ids = {1, 2};
  return inputs;
}

const naim::controller::PlaneExecutorCandidate* Find(
    const std::vector<naim::controller::PlaneExecutorCandidate>& candidates,
    const std::string& plane_name) {
  for (const auto& candidate : candidates)
    if (candidate.plane_name == plane_name)
      return &candidate;
  return nullptr;
}

// --- pure derivation tests ----------------------------------------------

void TestLocalPlaneDerives() {
  const auto state =
      MakePlaneState("alpha", "controller-local", "0.0.0.0", 8100);
  const auto inputs = SinglePlaneInputs(
      state, {}, {MakeGpuObservation("controller-local", "cuda")});
  const auto candidates =
      naim::controller::PlaneExecutorCatalog::Derive(inputs,
                                                     naim::PlaneExecutorPolicyConfig{});
  Expect(candidates.size() == 1, "one plane yields one candidate");
  const auto& candidate = candidates[0];
  Expect(candidate.derived, "a local-node plane with a gateway qualifies");
  Expect(candidate.skip_reason.empty(), "a derived candidate has no skip reason");
  const auto& profile = candidate.profile;
  Expect(profile.at("operation") == "llm.generate", "the default operation");
  Expect(profile.at("runtime") == "plane.alpha", "the runtime id is the plane id");
  Expect(candidate.endpoint == "http://127.0.0.1:8100",
         "a wildcard publish on the controller-local node is loopback");
  Expect(candidate.backend == "cuda", "the backend comes from the telemetry");
  Expect(candidate.model == "alpha-served", "the served model name wins");
  Expect(profile.at("model") == "alpha-served", "the model is advertised");
  Expect(profile.at("platform") == "linux/amd64", "the node platform is carried");
  Expect(profile.at("slots") == 1, "one replica yields one slot");
  Expect(profile.at("memory_bytes") == 24576LL * 1024 * 1024,
         "an exclusive instance takes the whole device memory");
  Expect(profile.at("driver") == "http", "the derived driver is http");
  Expect(profile.at("path") == "/v1/chat/completions", "the gateway chat path");
  Expect(profile.at("source") == "plane", "the source marker");
  Expect(profile.at("plane_name") == "alpha", "the plane name is carried");
  Expect(profile.at("input_schema").at("additionalProperties") == false,
         "the request schema is closed");
  Expect(profile.at("request_template").at("model") == "alpha-served",
         "the model is pinned inside the request template");
  Expect(profile.at("request_template").at("messages").is_array(),
         "the template carries the messages slot");
  Expect(profile.at("input_bindings").at("messages") == "/messages",
         "the messages binding");
  Expect(profile.at("allowed_user_ids") == Json::array({1, 2}),
         "the default allowlist is the resolved admin users");
  Expect(!profile.contains("prepare_allowed"),
         "no prepare account configured -> no prepare fields");
  Expect(!profile.contains("preparation"), "no preparation without an account");
  std::cout << "ok: plane-executors-local-plane\n";
}

void TestStoppedPlaneAndPrepare() {
  const auto state =
      MakePlaneState("beta", "controller-local", "127.0.0.1", 8200);
  auto inputs = SinglePlaneInputs(
      state, {}, {MakeGpuObservation("controller-local", "cuda")});
  inputs.planes[0].state = "stopped";
  naim::PlaneExecutorPolicyConfig policy;
  auto candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates[0].derived, "a stopped plane still derives");
  Expect(!candidates[0].profile.contains("prepare_allowed"),
         "without an account a stopped plane never advertises prepare");
  policy.prepare_user_id = 3;
  policy.prepare_key_id = "key-1";
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  const auto& profile = candidates[0].profile;
  Expect(profile.at("prepare_allowed") == true, "the account enables prepare");
  Expect(profile.at("preparation").at("start_plane") == "beta",
         "preparation starts the plane itself");
  Expect(profile.at("executor_user_id") == 3, "the prepare account user");
  Expect(profile.at("executor_key_id") == "key-1", "the prepare account key");
  // The plane state never enters the profile: starting it must not change
  // the digest between capabilities and execute.
  inputs.planes[0].state = "running";
  const auto again =
      naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(again[0].profile.dump() == profile.dump(),
         "the profile digest is stable across the plane state change");
  std::cout << "ok: plane-executors-stopped-and-prepare\n";
}
void TestSkipReasons() {
  const naim::PlaneExecutorPolicyConfig policy;
  // No gateway instance.
  auto state = MakePlaneState("nogw", "controller-local", "0.0.0.0", 8100,
                              /*with_gateway=*/false);
  auto candidates = naim::controller::PlaneExecutorCatalog::Derive(
      SinglePlaneInputs(state), policy);
  Expect(!candidates[0].derived && candidates[0].skip_reason == "no_gateway",
         "a plane without a gateway is skipped");
  // Gateway without a published port.
  state = MakePlaneState("noport", "controller-local", "0.0.0.0", 0);
  candidates = naim::controller::PlaneExecutorCatalog::Derive(
      SinglePlaneInputs(state), policy);
  Expect(!candidates[0].derived &&
             candidates[0].skip_reason == "no_published_port",
         "a gateway without a published port is skipped");
  // No model.
  state = MakePlaneState("nomodel", "controller-local", "0.0.0.0", 8100,
                         /*with_gateway=*/true, /*with_model=*/false);
  candidates = naim::controller::PlaneExecutorCatalog::Derive(
      SinglePlaneInputs(state), policy);
  Expect(!candidates[0].derived && candidates[0].skip_reason == "no_model",
         "a plane without a model is skipped");
  // No plane record.
  state = MakePlaneState("norow", "controller-local", "0.0.0.0", 8100);
  auto inputs = SinglePlaneInputs(state);
  inputs.planes.clear();
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(!candidates[0].derived && candidates[0].skip_reason == "no_plane_record",
         "a desired state without a plane row is skipped");
  // No allowed users.
  inputs = SinglePlaneInputs(
      MakePlaneState("nousers", "controller-local", "0.0.0.0", 8100), {},
      {MakeGpuObservation("controller-local", "cuda")});
  inputs.allowed_user_ids.clear();
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(!candidates[0].derived && candidates[0].skip_reason == "no_allowed_users",
         "an empty allowlist skips the plane");
  std::cout << "ok: plane-executors-skip-reasons\n";
}

void TestRemoteFleetEndpoints() {
  const naim::PlaneExecutorPolicyConfig policy;
  const std::vector<naim::HostObservation> cuda = {
      MakeGpuObservation("worker-remote", "cuda")};
  // A wildcard publish uses the advertised host with the published port.
  auto state = MakePlaneState("remote", "worker-remote", "0.0.0.0", 8100);
  auto inputs = SinglePlaneInputs(
      state, {MakeHost("worker-remote", "http://10.0.0.5:9999")}, cuda);
  auto candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates[0].derived &&
             candidates[0].endpoint == "http://10.0.0.5:8100",
         "a wildcard publish on a remote node uses the advertised address");
  // A published real address matching the advertised one is kept as is.
  state = MakePlaneState("remote2", "worker-remote", "10.0.0.5", 8100);
  inputs = SinglePlaneInputs(state, {MakeHost("worker-remote", "10.0.0.5")}, cuda);
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates[0].derived &&
             candidates[0].endpoint == "http://10.0.0.5:8100",
         "a fleet address publish is kept as is");
  // A published address outside the fleet is skipped.
  state = MakePlaneState("remote3", "worker-remote", "10.9.9.9", 8100);
  inputs = SinglePlaneInputs(state, {MakeHost("worker-remote", "10.0.0.5")}, cuda);
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(!candidates[0].derived &&
             candidates[0].skip_reason == "address_not_in_fleet",
         "an address outside the fleet is skipped");
  // An explicitly loopback-bound runtime on a remote node is skipped.
  state = MakePlaneState("remote4", "worker-remote", "127.0.0.1", 8100);
  inputs = SinglePlaneInputs(state, {MakeHost("worker-remote", "10.0.0.5")}, cuda);
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(!candidates[0].derived &&
             candidates[0].skip_reason == "remote_loopback_bound",
         "a remote loopback-bound runtime is skipped");
  // A remote node without an advertised address is skipped.
  state = MakePlaneState("remote5", "worker-remote", "0.0.0.0", 8100);
  inputs = SinglePlaneInputs(state, {MakeHost("worker-remote", "")}, cuda);
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(!candidates[0].derived &&
             candidates[0].skip_reason == "node_address_unknown",
         "a remote node without an address is skipped");
  // A node that is not connected is skipped.
  state = MakePlaneState("remote6", "worker-remote", "0.0.0.0", 8100);
  inputs = SinglePlaneInputs(
      state, {MakeHost("worker-remote", "10.0.0.5", "lost")}, cuda);
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(!candidates[0].derived &&
             candidates[0].skip_reason == "node_not_connected",
         "a disconnected node is skipped");
  std::cout << "ok: plane-executors-remote-fleet-endpoints\n";
}

void TestBackendResolution() {
  const naim::PlaneExecutorPolicyConfig policy;
  // A plane without GPU evidence advertises "cpu".
  auto state = MakePlaneState("cpuplane", "controller-local", "0.0.0.0", 8100,
                              /*with_gateway=*/true, /*with_model=*/true,
                              /*with_gpu=*/false);
  auto candidates = naim::controller::PlaneExecutorCatalog::Derive(
      SinglePlaneInputs(state), policy);
  Expect(candidates[0].derived && candidates[0].profile.at("backend") == "cpu",
         "a plane without GPU evidence is cpu");
  // The declared v2 backend is authoritative: the default "cuda" derives
  // even without any telemetry.
  state = MakePlaneState("gpuplane", "controller-local", "0.0.0.0", 8100);
  candidates = naim::controller::PlaneExecutorCatalog::Derive(
      SinglePlaneInputs(state), policy);
  Expect(candidates[0].derived && candidates[0].profile.at("backend") == "cuda",
         "the declared default backend derives without telemetry");
  // The declaration wins over contradicting telemetry.
  auto inputs = SinglePlaneInputs(
      state, {}, {MakeGpuObservation("controller-local", "rocm")});
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates[0].derived && candidates[0].profile.at("backend") == "cuda",
         "the declaration wins over contradicting telemetry");
  // An invalid declaration falls back to the node telemetry.
  state = MakePlaneState("fallback", "controller-local", "0.0.0.0", 8100);
  state.inference.gpu_backend = "";
  inputs = SinglePlaneInputs(
      state, {}, {MakeGpuObservation("controller-local", "rocm")});
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates[0].derived && candidates[0].profile.at("backend") == "rocm",
         "the telemetry is the fallback for an invalid declaration");
  // Neither a sensible declaration nor telemetry is skipped, never guessed.
  state = MakePlaneState("silent", "controller-local", "0.0.0.0", 8100);
  state.inference.gpu_backend = "";
  candidates = naim::controller::PlaneExecutorCatalog::Derive(
      SinglePlaneInputs(state), policy);
  Expect(!candidates[0].derived && candidates[0].skip_reason == "unknown_backend",
         "a GPU plane without declaration or telemetry is skipped");
  // A per-node declaration mixing backends is skipped.
  naim::DesiredState mixed =
      MakePlaneState("mixed", "worker-a", "0.0.0.0", 8100);
  naim::InstanceSpec second;
  second.name = "worker-mixed-b";
  second.role = naim::InstanceRole::Worker;
  second.plane_name = "mixed";
  second.node_name = "worker-b";
  second.gpu_device = "0";
  mixed.instances.push_back(second);
  naim::NodeInventory node_b;
  node_b.name = "worker-b";
  node_b.platform = "linux/amd64";
  node_b.gpu_devices = {"0"};
  node_b.gpu_memory_mb = {{"0", 16384}};
  mixed.nodes.push_back(node_b);
  mixed.inference.gpu_backend_by_node = {{"worker-a", "cuda"},
                                         {"worker-b", "rocm"}};
  candidates = naim::controller::PlaneExecutorCatalog::Derive(
      SinglePlaneInputs(mixed), policy);
  Expect(!candidates[0].derived && candidates[0].skip_reason == "mixed_backends",
         "nodes disagreeing on the backend are skipped");
  std::cout << "ok: plane-executors-backend-resolution\n";
}

void TestSlotsAndMemory() {
  // Replicas x slots_per_replica.
  auto state = MakePlaneState("multi", "controller-local", "0.0.0.0", 8100);
  for (int i = 0; i < 2; ++i) {
    naim::InstanceSpec infer;
    infer.name = "infer-multi-" + std::to_string(i);
    infer.role = naim::InstanceRole::Infer;
    infer.plane_name = "multi";
    infer.node_name = "controller-local";
    infer.gpu_device = "0";
    state.instances.push_back(infer);
  }
  auto inputs = SinglePlaneInputs(
      state, {}, {MakeGpuObservation("controller-local", "cuda")});
  naim::PlaneExecutorPolicyConfig policy;
  auto candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates[0].profile.at("slots") == 3,
         "three replicas yield three slots");
  policy.slots_per_replica = 4;
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates[0].profile.at("slots") == 12,
         "slots_per_replica scales the slots");
  // A shared GPU instance scales the memory by the fraction.
  state = MakePlaneState("shared", "controller-local", "0.0.0.0", 8100);
  for (auto& instance : state.instances)
    if (instance.role == naim::InstanceRole::Worker) {
      instance.share_mode = naim::GpuShareMode::Shared;
      instance.gpu_fraction = 0.5;
    }
  inputs = SinglePlaneInputs(
      state, {}, {MakeGpuObservation("controller-local", "cuda")});
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates[0].profile.at("memory_bytes") ==
             static_cast<std::int64_t>(12288.0 * 1024 * 1024),
         "a shared instance contributes its fraction");
  // The memory cap is the fallback without an inventory entry.
  state = MakePlaneState("capped", "controller-local", "0.0.0.0", 8100);
  state.nodes.front().gpu_memory_mb.clear();
  for (auto& instance : state.instances)
    if (instance.role == naim::InstanceRole::Worker)
      instance.memory_cap_mb = 8192;
  inputs = SinglePlaneInputs(
      state, {}, {MakeGpuObservation("controller-local", "cuda")});
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates[0].profile.at("memory_bytes") == 8192LL * 1024 * 1024,
         "the memory cap is the fallback");
  std::cout << "ok: plane-executors-slots-and-memory\n";
}

void TestAllowlistAndCap() {
  // The explicit policy list wins over the resolved admin users.
  auto state = MakePlaneState("alpha", "controller-local", "0.0.0.0", 8100);
  auto inputs = SinglePlaneInputs(
      state, {}, {MakeGpuObservation("controller-local", "cuda")});
  naim::PlaneExecutorPolicyConfig policy;
  policy.allowed_user_ids = {7};
  auto candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates[0].profile.at("allowed_user_ids") == Json::array({7}),
         "the explicit policy allowlist wins");
  // An unbounded allowlist is skipped, never truncated.
  policy.allowed_user_ids.clear();
  inputs.allowed_user_ids.clear();
  for (int i = 1; i <= 129; ++i)
    inputs.allowed_user_ids.push_back(i);
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(!candidates[0].derived &&
             candidates[0].skip_reason == "too_many_allowed_users",
         "an unbounded allowlist is skipped");
  // The plane cap truncates the alphabetically last planes.
  inputs.allowed_user_ids = {1};
  inputs.desired_states.clear();
  inputs.planes.clear();
  for (const auto* name : {"zeta", "alpha", "mid"}) {
    auto plane_state =
        MakePlaneState(name, "controller-local", "0.0.0.0", 8100);
    inputs.desired_states.push_back(std::move(plane_state));
    inputs.planes.push_back(MakePlaneRow(name, "running"));
  }
  policy.max_planes = 2;
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates.size() == 3, "every plane appears in the report");
  Expect(Find(candidates, "alpha")->derived && Find(candidates, "mid")->derived,
         "the first planes within the cap are derived");
  const auto* zeta = Find(candidates, "zeta");
  Expect(zeta && !zeta->derived && zeta->skip_reason == "too_many_planes",
         "the planes beyond the cap are skipped");
  // A misconfigured operation advertises nothing.
  policy.operation = "bogus";
  candidates = naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates.empty(), "an invalid operation policy advertises nothing");
  std::cout << "ok: plane-executors-allowlist-and-cap\n";
}

void TestDigestChangesWithThePlane() {
  const naim::PlaneExecutorPolicyConfig policy;
  auto state = MakePlaneState("alpha", "controller-local", "0.0.0.0", 8100);
  auto inputs = SinglePlaneInputs(
      state, {}, {MakeGpuObservation("controller-local", "cuda")});
  const auto before =
      naim::controller::PlaneExecutorCatalog::Derive(inputs, policy)[0]
          .profile.dump();
  // The same inputs derive byte-identical profiles (determinism).
  const auto again =
      naim::controller::PlaneExecutorCatalog::Derive(inputs, policy)[0]
          .profile.dump();
  Expect(before == again, "the derivation is deterministic");
  // A changed gateway port changes the profile: the sender's stale
  // capability must hit executor_revoked, never a silent swap.
  state = MakePlaneState("alpha", "controller-local", "0.0.0.0", 8200);
  inputs = SinglePlaneInputs(
      state, {}, {MakeGpuObservation("controller-local", "cuda")});
  const auto changed =
      naim::controller::PlaneExecutorCatalog::Derive(inputs, policy)[0]
          .profile.dump();
  Expect(before != changed, "a changed endpoint changes the profile digest");
  // A changed model changes the profile too.
  state = MakePlaneState("alpha", "controller-local", "0.0.0.0", 8100);
  state.bootstrap_model->served_model_name = "other-model";
  inputs = SinglePlaneInputs(
      state, {}, {MakeGpuObservation("controller-local", "cuda")});
  const auto remodeled =
      naim::controller::PlaneExecutorCatalog::Derive(inputs, policy)[0]
          .profile.dump();
  Expect(before != remodeled, "a changed model changes the profile digest");
  std::cout << "ok: plane-executors-digest-stability\n";
}

void TestMemberPlanes() {
  // A multi-model plane: the parent without its own model is skipped, each
  // member plane derives its own executor with its own model.
  const naim::PlaneExecutorPolicyConfig policy;
  naim::controller::PlaneExecutorInputs inputs;
  inputs.allowed_user_ids = {1};
  inputs.observations = {MakeGpuObservation("controller-local", "cuda")};
  auto parent = MakePlaneState("parent", "controller-local", "0.0.0.0", 8300,
                               /*with_gateway=*/true, /*with_model=*/false);
  inputs.desired_states.push_back(std::move(parent));
  inputs.planes.push_back(MakePlaneRow("parent", "running"));
  for (const auto* model : {"model-a", "model-b"}) {
    auto member = MakePlaneState(std::string("parent--") + model,
                                 "controller-local", "0.0.0.0", 8300);
    inputs.desired_states.push_back(std::move(member));
    inputs.planes.push_back(
        MakePlaneRow(std::string("parent--") + model, "running"));
  }
  const auto candidates =
      naim::controller::PlaneExecutorCatalog::Derive(inputs, policy);
  Expect(candidates.size() == 3, "every plane appears in the report");
  Expect(!Find(candidates, "parent")->derived &&
             Find(candidates, "parent")->skip_reason == "no_model",
         "a parent plane without its own model is skipped");
  const auto* a = Find(candidates, "parent--model-a");
  const auto* b = Find(candidates, "parent--model-b");
  Expect(a->derived && b->derived, "each member plane derives");
  Expect(a->profile.at("runtime") == "plane.parent--model-a" &&
             b->profile.at("runtime") == "plane.parent--model-b",
         "the member runtimes stay distinct");
  Expect(a->model == "parent--model-a-served", "the member model is carried");
  std::cout << "ok: plane-executors-member-planes\n";
}

void TestCollectFromStore() {
  const auto database = MakeTempDbPath("collect");
  std::filesystem::remove(database);
  naim::ControllerStore store(database);
  store.Initialize();
  const auto admin = store.CreateBootstrapAdmin("fixture-owner");
  const auto state =
      MakePlaneState("stored-plane", "controller-local", "0.0.0.0", 8100);
  store.ReplaceDesiredState(state, 1);
  store.UpsertRegisteredHost(MakeHost("controller-local", ""));
  store.UpsertHostObservation(MakeGpuObservation("controller-local", "cuda"));
  naim::controller::PlaneExecutorCatalog catalog;
  const auto candidates = catalog.Collect(store);
  Expect(candidates.size() == 1, "the stored plane derives");
  const auto& candidate = candidates[0];
  Expect(candidate.derived, "the stored plane qualifies");
  Expect(candidate.profile.at("runtime") == "plane.stored-plane",
         "the runtime id is the stored plane id");
  Expect(candidate.model == "stored-plane-served",
         "the bootstrap model survives the store round trip");
  // The canonical v2 projection renders the published port, so the stored
  // port (not the input one) is what the derivation must carry.
  const auto stored = store.LoadDesiredState("stored-plane");
  Expect(stored.has_value(), "the stored plane state loads");
  int published_port = 0;
  for (const auto& instance : stored->instances)
    if (instance.role == naim::InstanceRole::Interaction)
      for (const auto& port : instance.published_ports)
        if (published_port == 0 && port.host_port > 0)
          published_port = port.host_port;
  Expect(published_port > 0, "the published port survives the store round trip");
  Expect(candidate.endpoint ==
             "http://127.0.0.1:" + std::to_string(published_port),
         "the endpoint carries the canonical published port");
  Expect(candidate.backend == "cuda",
         "the declared backend survives the store round trip");
  Expect(candidate.profile.at("allowed_user_ids") == Json::array({admin.id}),
         "the default allowlist is the enabled admin users");
  const auto profiles = catalog.Profiles(store);
  Expect(profiles.size() == 1 &&
             profiles[0].at("plane_name") == "stored-plane",
         "Profiles yields the derived profile JSON");
  std::cout << "ok: plane-executors-collect-from-store\n";
}

}  // namespace

int plane_executor_catalog_tests() {
  TestLocalPlaneDerives();
  TestStoppedPlaneAndPrepare();
  TestSkipReasons();
  TestRemoteFleetEndpoints();
  TestBackendResolution();
  TestSlotsAndMemory();
  TestAllowlistAndCap();
  TestDigestChangesWithThePlane();
  TestMemberPlanes();
  TestCollectFromStore();
  return 0;
}