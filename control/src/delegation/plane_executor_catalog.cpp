#include "naim/control/delegation/plane_executor_catalog.h"

#include <algorithm>
#include <map>
#include <numeric>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "naim/control/infra/controller_local_node.h"
#include "naim/control/infra/controller_runtime_support_service.h"
#include "naim/runtime/runtime_status.h"
#include "naim/http/peer_controller_client.h"

namespace naim::controller {
namespace {

using Json = nlohmann::json;

// The operation family set the manual profile validation accepts (the same
// set as task_delegation_http.cpp Families): the derived operation must be
// a bounded family.subop of a known family.
bool IsValidOperation(const std::string& operation) {
  const auto split = operation.find('.');
  if (split == std::string::npos || split + 1 == operation.size() ||
      operation.size() > 128)
    return false;
  static const std::set<std::string> families = {"llm",   "training", "worker",
                                                 "voice", "browsing", "skills",
                                                 "app",   "knowledge"};
  return families.contains(operation.substr(0, split));
}

// Endpoint host normalization shared with the interaction/plane services:
// empty, 0.0.0.0 and :: are wildcard publishes, not addresses.
bool IsWildcardHost(const std::string& host) {
  return host.empty() || host == "0.0.0.0" || host == "::";
}

bool IsLoopbackHost(const std::string& host) {
  return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

// The address portion of a registered host's advertised address: scheme,
// path and port stripped (the gateway port comes from the published port).
std::string AdvertisedHost(const std::string& advertised) {
  std::string value = advertised;
  const auto scheme = value.find("://");
  if (scheme != std::string::npos)
    value = value.substr(scheme + 3);
  const auto slash = value.find('/');
  if (slash != std::string::npos)
    value = value.substr(0, slash);
  if (!value.empty() && value.front() == '[') {
    const auto close = value.find(']');
    if (close != std::string::npos)
      return value.substr(0, close + 1);
  }
  const auto colon = value.rfind(':');
  if (colon != std::string::npos)
    value = value.substr(0, colon);
  return value;
}

// The built-in OpenAI-style chat-completions contract every derived
// executor advertises. The model is pinned inside the request template and
// is NOT a bound input: a sender cannot replace it (same rule as manual
// profiles). The max_tokens bound comes from the policy.
Json InputSchema(int max_tokens) {
  Json message_properties = Json::object();
  message_properties["role"] = {{"type", "string"}, {"maxLength", 32}};
  message_properties["content"] = {{"type", "string"}, {"maxLength", 32768}};
  const Json message = {
      {"type", "object"},
      {"additionalProperties", false},
      {"required", Json::array({"role", "content"})},
      {"properties", message_properties}};
  const Json messages = {
      {"type", "array"},
      {"minItems", 1},
      {"maxItems", 64},
      {"items", message}};
  Json properties = Json::object();
  properties["messages"] = messages;
  properties["max_tokens"] = {{"type", "integer"},
                              {"minimum", 1},
                              {"maximum", max_tokens}};
  properties["temperature"] = {{"type", "number"},
                               {"minimum", 0},
                               {"maximum", 2}};
  properties["stream"] = {{"type", "boolean"}};
  return {
      {"type", "object"},
      {"additionalProperties", false},
      {"required", Json::array({"messages"})},
      {"properties", properties}};
}

Json InputBindings() {
  return {{"messages", "/messages"},
          {"max_tokens", "/max_tokens"},
          {"temperature", "/temperature"},
          {"stream", "/stream"}};
}

Json RequestTemplate(const std::string& model) {
  return {{"model", model},
          {"messages", Json::array()},
          {"stream", false},
          {"max_tokens", 512}};
}

// The gateway endpoint outcome: the resolved fleet-local URL, or the stable
// skip reason when the plane's runtime is not reachable inside this
// controller's own fleet.
struct EndpointOutcome {
  std::string endpoint;
  std::string skip_reason;
};

// Resolves the plane gateway's endpoint INSIDE this controller's fleet:
//   - the controller-local node: every publish shape is node-local (wildcard
//     and loopback normalize to 127.0.0.1; a real local address is kept);
//   - a remote node: it must be registered and connected; an explicitly
//     loopback-bound runtime stays unreachable without the hostd proxy
//     (skipped), a real published address must match the node's advertised
//     address, and a wildcard publish falls back to the advertised address.
EndpointOutcome ResolveGatewayEndpoint(
    const naim::InstanceSpec& gateway, const naim::PublishedPort& port,
    const std::map<std::string, const naim::RegisteredHostRecord*>& hosts) {
  const std::string host = port.host_ip;
  const std::string url_port = ":" + std::to_string(port.host_port);
  if (IsControllerLocalNodeName(gateway.node_name)) {
    if (IsWildcardHost(host) || IsLoopbackHost(host))
      return {"http://127.0.0.1" + url_port, {}};
    return {"http://" + host + url_port, {}};
  }
  const auto found = hosts.find(gateway.node_name);
  if (found == hosts.end() || found->second == nullptr ||
      found->second->registration_state != "registered" ||
      found->second->session_state != "connected")
    return {"", "node_not_connected"};
  const std::string advertised =
      AdvertisedHost(found->second->advertised_address);
  if (!IsWildcardHost(host)) {
    if (IsLoopbackHost(host))
      return {"", "remote_loopback_bound"};
    if (advertised.empty())
      return {"", "node_address_unknown"};
    if (advertised != host)
      return {"", "address_not_in_fleet"};
    return {"http://" + host + url_port, {}};
  }
  if (advertised.empty())
    return {"", "node_address_unknown"};
  return {"http://" + advertised + url_port, {}};
}

// The GPU backend outcome of the plane.
struct BackendOutcome {
  std::string backend;
  std::string skip_reason;
};

// The plane's GPU backend. GPU evidence (placed GPU instances, desired GPU
// nodes, or the plane's nodes carrying GPU devices) decides CPU vs GPU; the
// declared v2 backend (runtime.gpu_backend / gpu_backend_by_node) is
// authoritative for GPU planes, with the nodes' telemetry as the fallback
// for a missing or invalid declaration. Nodes disagreeing on the backend are
// skipped: one capability carries one backend.
BackendOutcome ResolveBackend(
    const naim::DesiredState& state,
    const std::vector<const naim::InstanceSpec*>& gpu_instances,
    const std::map<std::string, const naim::GpuTelemetrySnapshot*>& telemetry) {
  std::set<std::string> gpu_nodes;
  for (const auto* instance : gpu_instances)
    gpu_nodes.insert(instance->node_name);
  for (const auto& node : state.runtime_gpu_nodes)
    if (node.enabled)
      gpu_nodes.insert(node.node_name);
  for (const auto& node : state.nodes)
    if (!node.gpu_devices.empty())
      gpu_nodes.insert(node.name);
  if (gpu_nodes.empty())
    return {"cpu", {}};
  std::set<std::string> backends;
  for (const auto& node_name : gpu_nodes) {
    const auto by_node = state.inference.gpu_backend_by_node.find(node_name);
    std::string backend =
        by_node != state.inference.gpu_backend_by_node.end()
            ? by_node->second
            : state.inference.gpu_backend;
    if (backend != "cpu" && backend != "cuda" && backend != "rocm" &&
        backend != "vulkan") {
      // No sensible declaration: the node's telemetry is the fallback.
      const auto found = telemetry.find(node_name);
      backend = found != telemetry.end() && found->second != nullptr
                    ? found->second->ReportedBackend()
                    : std::string{};
    }
    if (backend != "cpu" && backend != "cuda" && backend != "rocm" &&
        backend != "vulkan")
      return {"", "unknown_backend"};
    backends.insert(backend);
  }
  if (backends.size() > 1)
    return {"", "mixed_backends"};
  return {*backends.begin(), {}};
}

// The plane's GPU memory budget in bytes: every GPU instance contributes
// its device's inventory memory scaled by the share fraction (a non-shared
// instance takes the whole device); the per-instance memory cap is the
// fallback when the inventory has no device entry. Without placed GPU
// instances the desired GPU allocation (runtime_gpu_nodes) contributes the
// same way. 0 stays 0: a task with a memory requirement then does not fit —
// honest, never optimistic.
std::int64_t DeriveMemoryBytes(
    const naim::DesiredState& state,
    const std::vector<const naim::InstanceSpec*>& gpu_instances) {
  std::int64_t total = 0;
  for (const auto* instance : gpu_instances) {
    std::int64_t bytes = 0;
    const auto node = std::find_if(
        state.nodes.begin(), state.nodes.end(),
        [&](const naim::NodeInventory& item) {
          return item.name == instance->node_name;
        });
    if (node != state.nodes.end() && instance->gpu_device.has_value()) {
      const auto memory = node->gpu_memory_mb.find(*instance->gpu_device);
      if (memory != node->gpu_memory_mb.end() && memory->second > 0) {
        const double fraction =
            instance->share_mode == naim::GpuShareMode::Shared
                ? std::clamp(instance->gpu_fraction, 0.05, 1.0)
                : 1.0;
        bytes = static_cast<std::int64_t>(static_cast<double>(memory->second) *
                                          1024.0 * 1024.0 * fraction);
      }
    }
    if (bytes == 0 && instance->memory_cap_mb.has_value() &&
        *instance->memory_cap_mb > 0)
      bytes = static_cast<std::int64_t>(*instance->memory_cap_mb) * 1024 * 1024;
    total += bytes;
  }
  if (total == 0) {
    for (const auto& gpu_node : state.runtime_gpu_nodes) {
      if (!gpu_node.enabled)
        continue;
      std::int64_t bytes = 0;
      if (gpu_node.memory_cap_mb.has_value() && *gpu_node.memory_cap_mb > 0) {
        bytes = static_cast<std::int64_t>(*gpu_node.memory_cap_mb) * 1024 *
                1024;
      } else {
        const auto inventory = std::find_if(
            state.nodes.begin(), state.nodes.end(),
            [&](const naim::NodeInventory& item) {
              return item.name == gpu_node.node_name;
            });
        if (inventory != state.nodes.end()) {
          const auto memory = inventory->gpu_memory_mb.find(gpu_node.gpu_device);
          if (memory != inventory->gpu_memory_mb.end() && memory->second > 0) {
            const double fraction =
                gpu_node.share_mode == naim::GpuShareMode::Shared
                    ? std::clamp(gpu_node.gpu_fraction, 0.05, 1.0)
                    : 1.0;
            bytes = static_cast<std::int64_t>(static_cast<double>(memory->second) *
                                              1024.0 * 1024.0 * fraction);
          }
        }
      }
      total += bytes;
    }
  }
  return std::min(total, static_cast<std::int64_t>(1) << 50);
}
// The defensive structural re-check of a derived profile: it mirrors the
// manual CheckedProfile invariants (minus the node-local endpoint rule,
// which the fleet resolution above already enforced). A violation is a
// derivation bug, never a silent advertisement: the plane is skipped.
bool CheckedPlaneProfile(const Json& profile) {
  try {
    if (!IsValidOperation(profile.at("operation").get<std::string>()))
      return false;
    const auto& schema = profile.at("input_schema");
    if (!schema.is_object() ||
        schema.value("type", std::string{}) != "object" ||
        schema.value("additionalProperties", true))
      return false;
    for (const auto& [name, pointer] : profile.at("input_bindings").items()) {
      if (!schema.at("properties").contains(name))
        return false;
      const auto path = pointer.get<std::string>();
      if (path.empty() || path.front() != '/' || path.size() > 256)
        return false;
      (void)Json::json_pointer(path);
    }
    const auto slots = profile.at("slots").get<int>();
    const auto memory = profile.at("memory_bytes").get<std::int64_t>();
    const auto runtime = profile.at("runtime").get<std::string>();
    if (slots < 1 || slots > 32 || memory < 0 || memory > (1LL << 50) ||
        runtime.empty() || runtime.size() > 128)
      return false;
    const auto backend = profile.at("backend").get<std::string>();
    if (backend != "cpu" && backend != "cuda" && backend != "rocm" &&
        backend != "vulkan")
      return false;
    if (profile.value("driver", std::string("http")) != "http")
      return false;
    const auto path = profile.at("path").get<std::string>();
    if (!path.starts_with("/v1/") ||
        path.find_first_of("?#\r\n") != std::string::npos ||
        path.find("..") != std::string::npos)
      return false;
    (void)PeerControllerClient::Endpoint(
        profile.at("endpoint").get<std::string>());
    const auto& users = profile.at("allowed_user_ids");
    if (!users.is_array() || users.empty() || users.size() > 128)
      return false;
    for (const auto& user : users)
      if (!user.is_number_integer() || user.get<int>() <= 0)
        return false;
    if (profile.value("prepare_allowed", false)) {
      if (profile.value("executor_user_id", 0) <= 0 ||
          profile.at("executor_key_id").get<std::string>().empty())
        return false;
      const auto& preparation = profile.at("preparation");
      if (!preparation.is_object() || !preparation.contains("start_plane"))
        return false;
      const auto plane = preparation.at("start_plane").get<std::string>();
      if (plane.empty() ||
          plane.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                                  "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") !=
              std::string::npos)
        return false;
    }
    return true;
  } catch (const std::exception&) {
    return false;
  }
}
// One plane's derivation. Never throws: every anomaly is a skip reason.
PlaneExecutorCandidate DerivePlane(
    const naim::DesiredState& state,
    const std::map<std::string, const naim::PlaneRecord*>& planes,
    const std::map<std::string, const naim::RegisteredHostRecord*>& hosts,
    const std::map<std::string, const naim::GpuTelemetrySnapshot*>& telemetry,
    const naim::PlaneExecutorPolicyConfig& policy,
    const std::vector<int>& default_users) {
  PlaneExecutorCandidate candidate;
  candidate.plane_name = state.plane_name;
  const auto skip = [&](const std::string& reason) {
    candidate.derived = false;
    candidate.skip_reason = reason;
    return candidate;
  };
  if (state.plane_name.empty())
    return skip("no_plane_name");
  // The plane row must exist (LoadDesiredStates joins planes anyway; a
  // desired state without a row is a store anomaly).
  if (!planes.count(state.plane_name))
    return skip("no_plane_record");
  // The gateway (Interaction) instance is the plane's /v1 entry point.
  const auto gateway = std::find_if(
      state.instances.begin(), state.instances.end(),
      [&](const naim::InstanceSpec& instance) {
        return instance.role == naim::InstanceRole::Interaction &&
               instance.plane_name == state.plane_name;
      });
  if (gateway == state.instances.end())
    return skip("no_gateway");
  const auto published = std::find_if(
      gateway->published_ports.begin(), gateway->published_ports.end(),
      [](const naim::PublishedPort& port) { return port.host_port > 0; });
  if (published == gateway->published_ports.end())
    return skip("no_published_port");
  // Model: the served name when declared, else the library id.
  std::string model;
  if (state.bootstrap_model.has_value())
    model = state.bootstrap_model->served_model_name.value_or(
        state.bootstrap_model->model_id);
  if (model.empty())
    return skip("no_model");
  // The plane's compute instances: Infer replicas size the slots, GPU
  // carriers (Infer/Worker) size the backend and the memory budget.
  std::vector<const naim::InstanceSpec*> gpu_instances;
  int replicas = 0;
  for (const auto& instance : state.instances) {
    if (instance.plane_name != state.plane_name)
      continue;
    if (instance.role == naim::InstanceRole::Infer)
      ++replicas;
    if ((instance.role == naim::InstanceRole::Infer ||
         instance.role == naim::InstanceRole::Worker) &&
        instance.gpu_device.has_value() && !instance.gpu_device->empty())
      gpu_instances.push_back(&instance);
  }
  const auto backend = ResolveBackend(state, gpu_instances, telemetry);
  if (!backend.skip_reason.empty())
    return skip(backend.skip_reason);
  const auto endpoint = ResolveGatewayEndpoint(*gateway, *published, hosts);
  if (!endpoint.skip_reason.empty())
    return skip(endpoint.skip_reason);
  // The runtime id stays bounded (the manual profile bound).
  const std::string runtime = "plane." + state.plane_name;
  if (runtime.size() > 128)
    return skip("runtime_id_too_long");
  // The submit allowlist: the explicit policy list, else the resolved
  // enabled admin users. Sorted + deduplicated for a stable digest.
  std::vector<int> users =
      policy.allowed_user_ids.empty() ? default_users : policy.allowed_user_ids;
  std::sort(users.begin(), users.end());
  users.erase(std::unique(users.begin(), users.end()), users.end());
  if (users.empty())
    return skip("no_allowed_users");
  if (users.size() > 128)
    return skip("too_many_allowed_users");
  // The gateway node's platform (observability; empty when unknown).
  std::string platform;
  const auto node = std::find_if(
      state.nodes.begin(), state.nodes.end(),
      [&](const naim::NodeInventory& item) {
        return item.name == gateway->node_name;
      });
  if (node != state.nodes.end())
    platform = node->platform;
  const int slots =
      std::clamp(std::max(1, replicas) * policy.slots_per_replica, 1, 32);
  Json profile = {
      {"source", "plane"},
      {"plane_name", state.plane_name},
      {"operation", policy.operation},
      {"runtime", runtime},
      {"backend", backend.backend},
      {"platform", platform},
      {"model", model},
      {"slots", slots},
      {"memory_bytes", DeriveMemoryBytes(state, gpu_instances)},
      {"allowed_user_ids", users},
      {"driver", "http"},
      {"endpoint", endpoint.endpoint},
      {"path", "/v1/chat/completions"},
      {"input_schema", InputSchema(policy.max_tokens)},
      {"input_bindings", InputBindings()},
      {"request_template", RequestTemplate(model)}};
  // Preparation (start_plane of the plane itself) only when the policy
  // configures the local executor account it runs under.
  if (policy.prepare_user_id > 0 && !policy.prepare_key_id.empty()) {
    profile["prepare_allowed"] = true;
    profile["executor_user_id"] = policy.prepare_user_id;
    profile["executor_key_id"] = policy.prepare_key_id;
    profile["preparation"] = {{"start_plane", state.plane_name}};
  }
  if (!CheckedPlaneProfile(profile))
    return skip("invalid_derivation");
  candidate.derived = true;
  candidate.endpoint = endpoint.endpoint;
  candidate.backend = backend.backend;
  candidate.model = model;
  candidate.slots = slots;
  candidate.profile = std::move(profile);
  return candidate;
}

}  // namespace

std::vector<PlaneExecutorCandidate> PlaneExecutorCatalog::Derive(
    const PlaneExecutorInputs& inputs,
    const naim::PlaneExecutorPolicyConfig& policy) {
  std::vector<PlaneExecutorCandidate> candidates;
  // A misconfigured policy advertises nothing (never a guess).
  if (!IsValidOperation(policy.operation))
    return candidates;
  std::map<std::string, const naim::PlaneRecord*> planes;
  for (const auto& plane : inputs.planes)
    planes.emplace(plane.name, &plane);
  std::map<std::string, const naim::RegisteredHostRecord*> hosts;
  for (const auto& host : inputs.hosts)
    hosts.emplace(host.node_name, &host);
  // The freshest parseable GPU telemetry per node (the UTC SQL timestamp
  // string order is chronological).
  ControllerRuntimeSupportService runtime_support;
  std::map<std::string, naim::GpuTelemetrySnapshot> telemetry;
  std::map<std::string, std::string> heartbeat_at;
  for (const auto& observation : inputs.observations) {
    const auto parsed = runtime_support.ParseGpuTelemetry(observation);
    if (!parsed)
      continue;
    const auto existing = heartbeat_at.find(observation.node_name);
    if (existing != heartbeat_at.end() &&
        existing->second >= observation.heartbeat_at)
      continue;
    heartbeat_at[observation.node_name] = observation.heartbeat_at;
    telemetry[observation.node_name] = *parsed;
  }
  std::map<std::string, const naim::GpuTelemetrySnapshot*> telemetry_view;
  for (const auto& [name, snapshot] : telemetry)
    telemetry_view[name] = &snapshot;
  // Deterministic plane order regardless of the store's row order; the cap
  // then truncates the alphabetically last planes.
  std::vector<std::size_t> order(inputs.desired_states.size());
  std::iota(order.begin(), order.end(), 0);
  std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
    return inputs.desired_states[a].plane_name <
           inputs.desired_states[b].plane_name;
  });
  std::size_t derived = 0;
  for (const std::size_t index : order) {
    auto candidate =
        DerivePlane(inputs.desired_states[index], planes, hosts, telemetry_view,
                    policy, inputs.allowed_user_ids);
    if (candidate.derived) {
      if (derived >= policy.max_planes) {
        candidate.derived = false;
        candidate.skip_reason = "too_many_planes";
        candidate.profile = Json();
        candidate.endpoint.clear();
        candidate.backend.clear();
        candidate.model.clear();
        candidate.slots = 0;
      } else {
        ++derived;
      }
    }
    candidates.push_back(std::move(candidate));
  }
  return candidates;
}

std::vector<PlaneExecutorCandidate> PlaneExecutorCatalog::Collect(
    naim::ControllerStore& store) const {
  PlaneExecutorInputs inputs;
  inputs.desired_states = store.LoadDesiredStates();
  inputs.planes = store.LoadPlanes();
  inputs.hosts = store.LoadRegisteredHosts();
  inputs.observations = store.LoadHostObservations();
  // The default submit allowlist: every enabled local admin user.
  for (const auto& user : store.LoadUsers())
    if (user.role == "admin" && !user.disabled)
      inputs.allowed_user_ids.push_back(user.id);
  return Derive(inputs, policy_);
}

std::vector<Json> PlaneExecutorCatalog::Profiles(
    naim::ControllerStore& store) const {
  std::vector<Json> profiles;
  for (const auto& candidate : Collect(store))
    if (candidate.derived)
      profiles.push_back(candidate.profile);
  return profiles;
}

}  // namespace naim::controller