#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

#include "naim/control/interaction/interaction_runtime_support_service.h"
#include "naim/control/interaction/interaction_service.h"
#include "naim/control/settings/control_settings.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"

namespace fs = std::filesystem;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string MakeTempDbPath(const std::string& test_name) {
  const auto unique_suffix =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root =
      fs::temp_directory_path() /
      ("naim-interaction-plane-resolver-tests-" +
       std::to_string(unique_suffix)) /
      test_name;
  std::error_code error;
  fs::remove_all(root, error);
  error.clear();
  fs::create_directories(root, error);
  Expect(!error, "failed to create test database directory: " + error.message());
  return (root / "controller.sqlite").string();
}

naim::DesiredState BuildRemotePlaneState() {
  naim::DesiredState state;
  state.plane_name = "remote-plane";
  state.plane_shared_disk_name = "remote-plane-shared";
  state.control_root = "/tmp/naim/control";
  state.plane_mode = naim::PlaneMode::Llm;
  state.inference.primary_infer_node = "buildhost";
  state.gateway.listen_host = "0.0.0.0";
  state.gateway.listen_port = 48158;
  naim::BootstrapModelSpec model;
  model.model_id = "test-model";
  model.served_model_name = "test-model";
  state.bootstrap_model = model;

  naim::NodeInventory node;
  node.name = "buildhost";
  node.execution_mode = naim::HostExecutionMode::Mixed;
  state.nodes.push_back(node);

  naim::InstanceSpec infer;
  infer.name = "infer-remote-plane";
  infer.role = naim::InstanceRole::Infer;
  infer.plane_name = state.plane_name;
  infer.node_name = "buildhost";
  state.instances.push_back(infer);

  naim::InstanceSpec interaction;
  interaction.name = "interaction-remote-plane";
  interaction.role = naim::InstanceRole::Interaction;
  interaction.plane_name = state.plane_name;
  interaction.node_name = "buildhost";
  interaction.published_ports.push_back(
      naim::PublishedPort{"0.0.0.0", 48158, 18110});
  state.instances.push_back(interaction);
  return state;
}

naim::DesiredState BuildLocalControllerPlaneState() {
  naim::DesiredState state = BuildRemotePlaneState();
  state.plane_name = "local-controller-plane";
  state.plane_shared_disk_name = "local-controller-plane-shared";
  state.inference.primary_infer_node = "controller-node";
  state.nodes.front().name = "controller-node";
  for (auto& instance : state.instances) {
    instance.plane_name = state.plane_name;
    instance.node_name = "controller-node";
  }
  state.instances.front().name = "infer-local-controller-plane";
  state.instances.back().name = "interaction-local-controller-plane";
  return state;
}

void SeedRemoteHost(
    const std::string& db_path,
    const std::string& advertised_address) {
  naim::ControllerStore store(db_path);
  store.Initialize();

  naim::RegisteredHostRecord host;
  host.node_name = "buildhost";
  host.advertised_address = advertised_address;
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "connected";
  host.transport_mode = "out";
  host.execution_mode = "mixed";
  store.UpsertRegisteredHost(host);
}

naim::controller::InteractionPlaneResolver MakeResolver(
    const naim::controller::ControlSettings& settings, bool probes_ready = false) {
  return naim::controller::InteractionPlaneResolver(
      settings.node_names, settings.direct_runtime,
      [](const naim::DesiredState& desired_state) {
        return naim::controller::InteractionRuntimeSupportService{}
            .FindInferInstanceName(desired_state);
      },
      [](const naim::HostObservation&) {
        return std::vector<naim::RuntimeProcessStatus>{};
      },
      [](const naim::HostObservation&, const std::string&) { return false; },
      [](const naim::DesiredState&, const naim::HostObservation&) {
        return std::optional<naim::RuntimeStatus>{};
      },
      [](const std::string& gateway_listen, int fallback_port) {
        return naim::controller::InteractionRuntimeSupportService{}
            .ParseInteractionTarget(gateway_listen, fallback_port);
      },
      [](const naim::DesiredState& desired_state) {
        return naim::controller::InteractionRuntimeSupportService{}
            .ResolvePlaneLocalInteractionTarget(desired_state);
      },
      [](naim::ControllerStore&, const naim::DesiredState&) { return 0; },
      [probes_ready](const std::optional<naim::controller::ControllerEndpointTarget>&,
         const std::string&) { return probes_ready; },
      [](const naim::DesiredState&, const std::string&) {
        return std::optional<std::string>{};
      });
}

void TestRemoteLoopbackInteractionUsesHostdProxy() {
  const naim::controller::ControlSettings settings;
  const std::string db_path = MakeTempDbPath("remote-loopback");
  SeedRemoteHost(db_path, "192.0.2.81");
  naim::ControllerStore store(db_path);
  store.Initialize();
  store.ReplaceDesiredState(BuildRemotePlaneState(), 7);

  const auto resolution = MakeResolver(settings).Resolve(db_path, "remote-plane");
  Expect(resolution.target.has_value(), "expected interaction target");
  Expect(
      resolution.target->node_name == "buildhost",
      "expected interaction target to keep remote node binding");
  Expect(
      resolution.target->route_via_hostd_proxy,
      "remote loopback interaction target should use hostd proxy");
  Expect(
      resolution.target->route_mode == "hostd-runtime-proxy",
      "remote loopback interaction target should expose hostd route mode");
  Expect(
      resolution.target->host == "127.0.0.1",
      "hostd proxy target should remain node-local loopback");
  Expect(
      !resolution.target->direct_proxy_token.empty(),
      "hostd proxy should forward the controller runtime proxy token");
  Expect(
      resolution.target->direct_proxy_token ==
          store.LoadOrCreatePlaneRuntimeToken("remote-plane"),
      "hostd proxy must use the plane-scoped stored token");

  std::cout << "ok: interaction-plane-resolver-remote-loopback-hostd-proxy"
            << '\n';
}

void TestConfiguredControllerNodeUsesDirectLoopbackRoute() {
  naim::controller::ControlSettings settings;
  settings.node_names.node_agent = "controller-node";
  const std::string db_path = MakeTempDbPath("local-controller-loopback");
  naim::ControllerStore store(db_path);
  store.Initialize();
  store.ReplaceDesiredState(BuildLocalControllerPlaneState(), 7);

  const auto resolution =
      MakeResolver(settings).Resolve(db_path, "local-controller-plane");

  Expect(resolution.target.has_value(), "expected interaction target");
  Expect(
      resolution.target->node_name == "controller-node",
      "expected interaction target to keep configured controller node binding");
  Expect(
      !resolution.target->route_via_hostd_proxy,
      "configured controller node loopback target should use direct routing");
  Expect(
      resolution.target->route_mode != "hostd-runtime-proxy",
      "direct loopback target should not expose hostd proxy route mode");
  Expect(
      resolution.target->host == "127.0.0.1",
      "direct target should keep loopback host");
  Expect(
      !resolution.target->direct_proxy_token.empty(),
      "controller direct interaction route should carry the runtime proxy token");
  Expect(
      resolution.target->direct_proxy_token ==
          store.LoadOrCreatePlaneRuntimeToken(
              "local-controller-plane"),
      "direct interaction route must use the plane-scoped stored token");

  std::cout << "ok: interaction-plane-resolver-controller-node-direct-loopback"
            << '\n';
}

void TestConfiguredRemoteNodeUsesTrustedDirectRoute() {
  naim::controller::ControlSettings settings;
  settings.direct_runtime.routes = "other-node=10.102.0.9, buildhost=10.102.0.2";
  const std::string db_path = MakeTempDbPath("remote-direct-runtime");
  SeedRemoteHost(db_path, "192.0.2.81");
  naim::ControllerStore store(db_path);
  store.Initialize();
  store.ReplaceDesiredState(BuildRemotePlaneState(), 7);

  const auto resolution = MakeResolver(settings).Resolve(db_path, "remote-plane");
  const auto stored_state = store.LoadDesiredState("remote-plane");
  Expect(stored_state.has_value(), "expected stored desired state");
  const int published_port =
      stored_state->instances.back().published_ports.front().host_port;

  Expect(resolution.target.has_value(), "expected interaction target");
  Expect(
      !resolution.target->route_via_hostd_proxy,
      "configured remote interaction target should use direct routing");
  Expect(
      resolution.target->route_mode == "trusted-direct-runtime",
      "configured remote target should expose trusted direct route mode");
  Expect(
      resolution.target->host == "10.102.0.2",
      "configured remote target should use its mapped host");
  Expect(
      resolution.target->port == published_port,
      "configured remote target should preserve its published port, got " +
          std::to_string(resolution.target->port));
  Expect(
      resolution.target->raw ==
          "http://10.102.0.2:" + std::to_string(published_port),
      "configured remote target should expose the routable endpoint");
  Expect(
      !resolution.target->direct_proxy_token.empty(),
      "trusted direct route should carry the plane-scoped token");

  std::cout << "ok: interaction-plane-resolver-remote-trusted-direct" << '\n';
}

void TestUnsafeConfiguredRemoteRouteFallsBackToHostd() {
  naim::controller::ControlSettings settings;
  settings.direct_runtime.routes = "buildhost=http://10.102.0.2/runtime";
  const std::string db_path = MakeTempDbPath("unsafe-remote-direct-runtime");
  SeedRemoteHost(db_path, "192.0.2.81");
  naim::ControllerStore store(db_path);
  store.Initialize();
  store.ReplaceDesiredState(BuildRemotePlaneState(), 7);

  const auto resolution = MakeResolver(settings).Resolve(db_path, "remote-plane");

  Expect(resolution.target.has_value(), "expected interaction target");
  Expect(
      resolution.target->route_via_hostd_proxy,
      "unsafe direct route must fall back to hostd");
  Expect(
      resolution.target->host == "127.0.0.1",
      "unsafe direct route must not replace the node-local target");

  std::cout << "ok: interaction-plane-resolver-unsafe-direct-fallback" << '\n';
}

void TestIpv6ConfiguredRemoteRouteFallsBackToHostd() {
  naim::controller::ControlSettings settings;
  settings.direct_runtime.routes = "buildhost=fd00::2";
  const std::string db_path = MakeTempDbPath("ipv6-remote-direct-runtime");
  SeedRemoteHost(db_path, "192.0.2.81");
  naim::ControllerStore store(db_path);
  store.Initialize();
  store.ReplaceDesiredState(BuildRemotePlaneState(), 7);

  const auto resolution = MakeResolver(settings).Resolve(db_path, "remote-plane");

  Expect(resolution.target.has_value(), "expected interaction target");
  Expect(
      resolution.target->route_via_hostd_proxy,
      "unsupported IPv6 direct route must fall back to hostd");

  std::cout << "ok: interaction-plane-resolver-ipv6-direct-fallback" << '\n';
}

void TestProbedReplicaWithoutHostObservation() {
  naim::controller::ControlSettings settings;
  settings.node_names.node_agent = "buildhost";
  for (const bool multiple : {false, true}) {
    const auto db_path = MakeTempDbPath(multiple ? "multiple-probed-replicas"
                                                 : "one-probed-replica");
    naim::ControllerStore store(db_path);
    store.Initialize();
    auto state = BuildRemotePlaneState();
    state.inference.runtime_engine = "vllm";
    state.inference.distributed_backend = "mp";
    for (int index = 0; index < (multiple ? 2 : 1); ++index) {
      naim::InstanceSpec worker;
      worker.name = "worker-probed-" + std::to_string(index);
      worker.role = naim::InstanceRole::Worker;
      worker.node_name = "buildhost";
      worker.plane_name = state.plane_name;
      worker.gpu_device = std::to_string(index);
      worker.gpu_fraction = 1.0;
      worker.private_disk_size_gb = 1;
      worker.environment["NAIM_INFER_INSTANCE_NAME"] =
          "infer-probed-" + std::to_string(index);
      state.instances.push_back(worker);
    }
    store.ReplaceDesiredState(state, 1);
    store.UpdatePlaneState(state.plane_name, "running");
    const auto unavailable = MakeResolver(settings).Resolve(db_path, state.plane_name);
    Expect(!unavailable.status_payload.value("ready", true),
           "failed probes must keep the plane unavailable");
    const auto probed = MakeResolver(settings, true).Resolve(db_path, state.plane_name);
    Expect(!probed.observation.has_value(),
           "fixture must have no host observation");
    Expect(probed.status_payload.value("ready", false) == !multiple,
           "one probed endpoint can establish only one replica: " +
               std::to_string(multiple) + " reason=" +
               probed.status_payload.value("reason", "") + " expected=" +
               probed.status_payload.at("replica_groups_expected").dump() +
               " ready=" +
               probed.status_payload.at("replica_groups_ready").dump());
    Expect(probed.status_payload.at("replica_groups_expected") == 1 &&
               probed.status_payload.at("worker_group_expected") ==
                   (multiple ? 2 : 1),
           "fixture must retain its distributed worker count");
  }
}

naim::RuntimeProcessStatus ReadyInstance(
    const std::string& name, const std::string& role, const std::string& node) {
  naim::RuntimeProcessStatus status;
  status.instance_name = name;
  status.instance_role = role;
  status.node_name = node;
  status.ready = true;
  status.runtime_phase = "running";
  return status;
}

void TestLlamaReplicasOnTwoNodesAreReady() {
  naim::controller::ControlSettings settings;
  settings.node_names.node_agent = "buildhost";
  const auto db_path = MakeTempDbPath("llama-replicas-two-nodes");
  naim::ControllerStore store(db_path);
  store.Initialize();
  auto state = BuildRemotePlaneState();
  state.inference.runtime_engine = "llama.cpp";
  naim::NodeInventory second_node;
  second_node.name = "node2";
  second_node.execution_mode = naim::HostExecutionMode::Mixed;
  state.nodes.push_back(second_node);
  for (const auto& [suffix, node] :
       {std::pair<std::string, std::string>{"a", "buildhost"}, {"b", "node2"}}) {
    naim::InstanceSpec worker;
    worker.name = "worker-remote-plane-" + suffix;
    worker.role = naim::InstanceRole::Worker;
    worker.node_name = node;
    worker.plane_name = state.plane_name;
    worker.environment["NAIM_INFER_INSTANCE_NAME"] = "infer-remote-plane-" + suffix;
    worker.gpu_device = "0";
    worker.gpu_fraction = 1.0;
    worker.private_disk_size_gb = 1;
    state.instances.push_back(worker);
    naim::WorkerGroupMemberSpec member;
    member.name = worker.name;
    member.node_name = node;
    member.infer_instance_name = "infer-remote-plane-" + suffix;
    state.worker_group.members.push_back(member);
  }
  state.worker_group.expected_workers = 2;
  store.ReplaceDesiredState(state, 1);
  store.UpdatePlaneState(state.plane_name, "running");

  naim::HostObservation primary;
  primary.node_name = "buildhost";
  primary.plane_name = state.plane_name;
  primary.instance_runtime_json = naim::SerializeRuntimeStatusListJson({
      ReadyInstance("infer-remote-plane", "infer", "buildhost"),
      ReadyInstance("worker-remote-plane-a", "worker", "buildhost"),
  });
  store.UpsertHostObservation(primary);
  naim::HostObservation second;
  second.node_name = "node2";
  second.plane_name = state.plane_name;
  second.instance_runtime_json = naim::SerializeRuntimeStatusListJson({
      ReadyInstance("worker-remote-plane-b", "worker", "node2"),
      ReadyInstance("worker-other-plane", "worker", "node2"),
  });
  store.UpsertHostObservation(second);

  const auto parse = [](const naim::HostObservation& observation) {
    return naim::DeserializeRuntimeStatusListJson(observation.instance_runtime_json);
  };
  const naim::controller::InteractionPlaneResolver resolver(
      settings.node_names, settings.direct_runtime,
      [](const naim::DesiredState& desired_state) {
        return naim::controller::InteractionRuntimeSupportService{}
            .FindInferInstanceName(desired_state);
      },
      parse,
      [](const naim::HostObservation&, const std::string&) { return true; },
      [parse](const naim::DesiredState& desired_state,
              const naim::HostObservation& observation) {
        return naim::controller::InteractionRuntimeSupportService{}
            .BuildPlaneScopedRuntimeStatus(desired_state, observation, parse);
      },
      [](const std::string& gateway_listen, int fallback_port) {
        return naim::controller::InteractionRuntimeSupportService{}
            .ParseInteractionTarget(gateway_listen, fallback_port);
      },
      [](const naim::DesiredState& desired_state) {
        return naim::controller::InteractionRuntimeSupportService{}
            .ResolvePlaneLocalInteractionTarget(desired_state);
      },
      [](naim::ControllerStore&, const naim::DesiredState&) { return 2; },
      [](const std::optional<naim::controller::ControllerEndpointTarget>&,
         const std::string&) { return true; },
      [](const naim::DesiredState&, const std::string&) {
        return std::optional<std::string>{};
      });

  const auto resolution = resolver.Resolve(db_path, state.plane_name);
  Expect(resolution.status_payload.at("replica_groups_expected") == 2 &&
             resolution.status_payload.at("replica_groups_ready") == 2,
         "the worker of the second node must count for its replica group: " +
             resolution.status_payload.dump());
  Expect(resolution.status_payload.value("reason", "") != "worker_group_partial",
         "replicas on two nodes must not be partial: " +
             resolution.status_payload.value("reason", ""));

  // Both workers stay up even when the gateway loses all model endpoints.
  naim::RuntimeStatus runtime;
  runtime.plane_name = state.plane_name;
  runtime.instance_name = "infer-remote-plane";
  runtime.active_model_ready = true;
  runtime.gateway_ready = true;
  runtime.replica_health_managed = true;
  const auto now_ms = [] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
  };
  runtime.replica_health_unix_ms = now_ms();
  runtime.replica_groups_expected = 2;
  const auto resolve = [&](int healthy, int failed) {
    runtime.replica_groups_ready = healthy;
    runtime.replica_groups_degraded = failed;
    runtime.inference_ready = healthy > 0;
    runtime.ready = runtime.launch_ready = healthy == 2;
    primary.runtime_status_json = naim::SerializeRuntimeStatusJson(runtime);
    store.UpsertHostObservation(primary);
    return resolver.Resolve(db_path, state.plane_name);
  };
  for (const int healthy : {2, 1, 0, 2}) {
    const auto result = resolve(healthy, 2 - healthy);
    const auto& status = result.status_payload;
    Expect(status.at("replica_groups_ready") == healthy &&
               status.at("replica_groups_degraded") == 2 - healthy &&
               status.at("ready") == (healthy == 2) &&
               result.CanServe() == (healthy > 0) &&
               result.NoReadyReplicas() == (healthy == 0),
           "gateway counts must override worker liveness: " + status.dump());
  }
  const auto pending = resolve(0, 0);
  Expect(!pending.CanServe() && pending.status_payload.at("replica_groups_degraded") == 0,
         "unobserved replicas must not count as healthy or failed");
  Expect(!resolve(3, 0).CanServe(), "invalid replica counts must fail closed");
  runtime.gateway_ready = false;
  Expect(!resolve(1, 1).CanServe(), "partial capacity requires a working gateway");
  runtime.gateway_ready = true;
  runtime.active_model_ready = false;
  Expect(!resolve(1, 1).CanServe(), "partial capacity requires an active model");
  runtime.active_model_ready = true;
  runtime.replica_health_unix_ms = now_ms() - 60000;
  Expect(!resolve(2, 0).CanServe(), "expired health must not enable routing");

  runtime.plane_name = "other-plane";
  auto infer = ReadyInstance("infer-remote-plane", "infer", "buildhost");
  infer.plane_name = state.plane_name;
  infer.replica_health = naim::ReplicaHealthStatus{2, 1, 1, true, true, true, false, now_ms()};
  primary.instance_runtime_json = naim::SerializeRuntimeStatusListJson({infer});
  const auto scoped = resolve(2, 0);
  Expect(scoped.CanServe() && !scoped.status_payload.at("ready").get<bool>() &&
             scoped.status_payload.at("replica_groups_ready") == 1,
         "each plane must keep its own gateway observations: " + scoped.status_payload.dump());
  std::cout << "ok: interaction-plane-resolver-llama-replicas-two-nodes" << '\n';
}

} // namespace

int interaction_plane_resolver_tests() {
  TestProbedReplicaWithoutHostObservation();
  TestLlamaReplicasOnTwoNodesAreReady();
  TestRemoteLoopbackInteractionUsesHostdProxy();
  TestConfiguredControllerNodeUsesDirectLoopbackRoute();
  TestConfiguredRemoteNodeUsesTrustedDirectRoute();
  TestUnsafeConfiguredRemoteRouteFallsBackToHostd();
  TestIpv6ConfiguredRemoteRouteFallsBackToHostd();
  return 0;
}
