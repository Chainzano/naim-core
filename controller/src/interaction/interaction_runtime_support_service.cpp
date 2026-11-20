#include "interaction/interaction_runtime_support_service.h"
#include "naim/runtime/readiness_policy.h"
#include "naim/state/worker_group_topology.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <vector>

namespace naim::controller {

namespace {

bool IsVllmTurboQuantKvCacheDtype(const std::string& value) {
  return value == "turboquant_3bit_nc" || value == "turboquant_4bit_nc" ||
         value == "turboquant_k3v4_nc" || value == "turboquant_k8v4";
}

std::string TrimCopy(const std::string& value) {
  const auto first = std::find_if_not(
      value.begin(), value.end(), [](unsigned char character) {
        return std::isspace(character) != 0;
      });
  const auto last = std::find_if_not(
      value.rbegin(), value.rend(), [](unsigned char character) {
        return std::isspace(character) != 0;
      }).base();
  return first < last ? std::string(first, last) : std::string{};
}

bool IsSafeDirectRuntimeHost(const std::string& host) {
  if (host.empty() || host == "0.0.0.0" || host == "::" ||
      host == "127.0.0.1" || host == "localhost" || host == "::1") {
    return false;
  }
  return host.find("://") == std::string::npos &&
         host.find(':') == std::string::npos &&
         host.find('/') == std::string::npos &&
         host.find('\\') == std::string::npos &&
         std::none_of(host.begin(), host.end(), [](unsigned char character) {
           return std::isspace(character) != 0 || std::iscntrl(character) != 0;
         });
}

}  // namespace

std::string InteractionRuntimeSupportService::NormalizeInteractionHost(
    const std::string& host) const {
  if (host == "0.0.0.0" || host == "::" || host.empty()) {
    return "127.0.0.1";
  }
  return host;
}

std::optional<ControllerEndpointTarget>
InteractionRuntimeSupportService::ParseInteractionTarget(
    const std::string& gateway_listen,
    int fallback_port) const {
  std::string host = "127.0.0.1";
  int port = fallback_port;
  if (!gateway_listen.empty()) {
    const std::size_t colon = gateway_listen.rfind(':');
    if (colon != std::string::npos) {
      host = NormalizeInteractionHost(gateway_listen.substr(0, colon));
      port = std::stoi(gateway_listen.substr(colon + 1));
    }
  }
  if (port <= 0) {
    return std::nullopt;
  }
  return ParseControllerEndpointTarget(host + ":" + std::to_string(port));
}

std::optional<ControllerEndpointTarget>
InteractionRuntimeSupportService::ResolvePlaneLocalInteractionTarget(
    const naim::DesiredState& desired_state) const {
  const auto interaction_instance_name = FindInteractionInstanceName(desired_state);
  if (!interaction_instance_name.has_value()) {
    return std::nullopt;
  }
  const auto instance_it = std::find_if(
      desired_state.instances.begin(),
      desired_state.instances.end(),
      [&](const naim::InstanceSpec& instance) {
        return instance.name == *interaction_instance_name &&
               instance.role == naim::InstanceRole::Interaction;
      });
  if (instance_it == desired_state.instances.end()) {
    return std::nullopt;
  }
  const auto published = std::find_if(
      instance_it->published_ports.begin(),
      instance_it->published_ports.end(),
      [](const naim::PublishedPort& port) { return port.host_port > 0; });
  if (published == instance_it->published_ports.end()) {
    return std::nullopt;
  }
  ControllerEndpointTarget target;
  target.host = NormalizeInteractionHost(published->host_ip);
  target.port = published->host_port;
  target.raw = "http://" + target.host + ":" + std::to_string(target.port);
  return target;
}

std::optional<std::string>
InteractionRuntimeSupportService::ResolveConfiguredDirectRuntimeHost(
    const std::string& node_name) const {
  if (node_name.empty()) {
    return std::nullopt;
  }
  const char* configured =
      std::getenv("NAIM_CONTROLLER_DIRECT_RUNTIME_ROUTES");
  if (configured == nullptr || *configured == '\0') {
    return std::nullopt;
  }

  const std::string routes(configured);
  std::size_t offset = 0;
  while (offset <= routes.size()) {
    const std::size_t separator = routes.find(',', offset);
    const std::string entry = TrimCopy(routes.substr(
        offset,
        separator == std::string::npos ? std::string::npos
                                       : separator - offset));
    const std::size_t assignment = entry.find('=');
    if (assignment != std::string::npos &&
        TrimCopy(entry.substr(0, assignment)) == node_name) {
      const std::string host = TrimCopy(entry.substr(assignment + 1));
      return IsSafeDirectRuntimeHost(host)
                 ? std::optional<std::string>(host)
                 : std::nullopt;
    }
    if (separator == std::string::npos) {
      break;
    }
    offset = separator + 1;
  }
  return std::nullopt;
}

std::optional<std::string> InteractionRuntimeSupportService::FindInferInstanceName(
    const naim::DesiredState& desired_state) const {
  for (const auto& instance : desired_state.instances) {
    if (instance.role == naim::InstanceRole::Infer &&
        instance.plane_name == desired_state.plane_name) {
      return instance.name;
    }
  }
  return std::nullopt;
}

std::optional<std::string> InteractionRuntimeSupportService::FindInteractionInstanceName(
    const naim::DesiredState& desired_state) const {
  for (const auto& instance : desired_state.instances) {
    if (instance.role == naim::InstanceRole::Interaction &&
        instance.plane_name == desired_state.plane_name) {
      return instance.name;
    }
  }
  return std::nullopt;
}

std::vector<std::string> InteractionRuntimeSupportService::FindWorkerInstanceNames(
    const naim::DesiredState& desired_state) const {
  std::vector<std::string> names;
  for (const auto& instance : desired_state.instances) {
    if (instance.role == naim::InstanceRole::Worker &&
        instance.plane_name == desired_state.plane_name) {
      names.push_back(instance.name);
    }
  }
  return names;
}

std::optional<naim::RuntimeProcessStatus>
InteractionRuntimeSupportService::FindInstanceRuntimeStatus(
    const std::vector<naim::RuntimeProcessStatus>& statuses,
    const std::string& instance_name) const {
  for (const auto& status : statuses) {
    if (status.instance_name == instance_name) {
      return status;
    }
  }
  return std::nullopt;
}

bool InteractionRuntimeSupportService::ProbeControllerTargetOk(
    const std::optional<ControllerEndpointTarget>& target,
    const std::string& path) const {
  if (!target.has_value()) {
    return false;
  }
  try {
    std::vector<std::pair<std::string, std::string>> headers;
    if (!target->direct_proxy_token.empty()) {
      headers.emplace_back("x-naim-interaction-direct-proxy-token",
                           target->direct_proxy_token);
    }
    const HttpResponse response =
        SendControllerHttpRequest(*target, "GET", path, "", headers);
    return response.status_code >= 200 && response.status_code < 300;
  } catch (const std::exception&) {
    return false;
  }
}

std::optional<naim::RuntimeStatus>
InteractionRuntimeSupportService::BuildPlaneScopedRuntimeStatus(
    const naim::DesiredState& desired_state,
    const naim::HostObservation& observation,
    const std::function<std::vector<naim::RuntimeProcessStatus>(
        const naim::HostObservation&)>& parse_instance_runtime_statuses) const {
  const auto infer_instance_name = FindInferInstanceName(desired_state);
  if (!infer_instance_name.has_value()) {
    return std::nullopt;
  }

  const auto instance_statuses = parse_instance_runtime_statuses(observation);
  const auto infer_status =
      FindInstanceRuntimeStatus(instance_statuses, *infer_instance_name);
  if (!infer_status.has_value()) {
    return std::nullopt;
  }

  naim::RuntimeStatus runtime;
  if (!observation.runtime_status_json.empty()) {
    try {
      const auto parsed =
          naim::DeserializeRuntimeStatusJson(observation.runtime_status_json);
      if (parsed.plane_name == desired_state.plane_name &&
          parsed.instance_name == *infer_instance_name) {
        runtime = parsed;
      }
    } catch (const std::exception&) {
    }
  }

  const auto worker_instance_names = FindWorkerInstanceNames(desired_state);
  const InteractionReplicaGroupSummary replica_summary =
      interaction_replica_group_summary_builder_.Build(
          desired_state, instance_statuses);

  runtime.plane_name = desired_state.plane_name;
  runtime.control_root = desired_state.control_root;
  runtime.primary_infer_node = desired_state.inference.primary_infer_node;
  runtime.instance_name = infer_status->instance_name;
  runtime.instance_role = infer_status->instance_role;
  runtime.node_name = infer_status->node_name;
  runtime.data_parallel_mode = desired_state.inference.data_parallel_mode;
  runtime.data_parallel_lb_mode = desired_state.inference.data_parallel_lb_mode;
  runtime.data_parallel_size = replica_summary.data_parallel_size;
  runtime.data_parallel_size_local_max = replica_summary.data_parallel_size_local_max;
  if (desired_state.inference.runtime_engine == "llama.cpp" &&
      desired_state.inference.distributed_backend == "llama_rpc") {
    runtime.runtime_backend = "llama-rpc-head";
  } else {
    runtime.runtime_backend = desired_state.inference.runtime_engine;
  }
  runtime.runtime_phase = infer_status->runtime_phase;
  runtime.replica_groups_expected = replica_summary.expected_replica_groups;
  runtime.replica_groups_ready = replica_summary.ready_replica_groups;
  runtime.replica_groups_degraded = replica_summary.degraded_replica_groups;
  runtime.api_endpoints_expected = replica_summary.expected_api_endpoints;
  runtime.api_endpoints_ready = replica_summary.ready_api_endpoints;
  runtime.enabled_gpu_nodes = static_cast<int>(worker_instance_names.size());
  runtime.registry_entries = replica_summary.ready_worker_members;
  runtime.runtime_pid = infer_status->runtime_pid;
  runtime.engine_pid = infer_status->engine_pid;
  runtime.supervisor_pid = infer_status->runtime_pid;
  if (desired_state.turboquant.has_value() && desired_state.turboquant->enabled) {
    runtime.turboquant_enabled = true;
    if (desired_state.inference.runtime_engine == "llama.cpp") {
      runtime.active_cache_type_k =
          desired_state.turboquant->cache_type_k.value_or("turbo4");
      runtime.active_cache_type_v =
          desired_state.turboquant->cache_type_v.value_or("turbo4");
    } else if (desired_state.inference.runtime_engine == "vllm" &&
               IsVllmTurboQuantKvCacheDtype(desired_state.inference.kv_cache_dtype)) {
      runtime.active_cache_type_k = desired_state.inference.kv_cache_dtype;
      runtime.active_cache_type_v = desired_state.inference.kv_cache_dtype;
    }
  }
  if (desired_state.bootstrap_model.has_value()) {
    runtime.active_model_id = desired_state.bootstrap_model->model_id;
    runtime.active_served_model_name =
        desired_state.bootstrap_model->served_model_name.value_or(std::string{});
  }
  runtime.cached_local_model_path = infer_status->model_path;
  runtime.model_path = infer_status->model_path;
  runtime.gpu_device = infer_status->gpu_device;
  runtime.started_at = infer_status->started_at;
  runtime.last_activity_at = infer_status->last_activity_at;
  runtime.gateway_listen =
      "0.0.0.0:" + std::to_string(desired_state.gateway.listen_port);
  runtime.gateway_health_url =
      "http://127.0.0.1:" + std::to_string(desired_state.gateway.listen_port) +
      "/health";
  runtime.upstream_models_url =
      "http://127.0.0.1:" + std::to_string(desired_state.gateway.listen_port) +
      "/v1/models";
  runtime.inference_health_url = runtime.gateway_health_url;
  runtime.active_model_ready = true;
  runtime.gateway_plan_ready = true;
  const auto target =
      ParseInteractionTarget(runtime.gateway_listen, desired_state.gateway.listen_port);
  const bool observed_gateway_ready = runtime.gateway_ready;
  const bool observed_inference_ready = runtime.inference_ready;
  runtime.gateway_ready =
      ProbeControllerTargetOk(target, "/health") ||
      observed_gateway_ready ||
      infer_status->ready;
  runtime.inference_ready =
      ProbeControllerTargetOk(target, "/v1/models") ||
      observed_inference_ready ||
      infer_status->ready;
  const bool has_external_replicas =
      naim::DataParallelEnabled(desired_state.inference) ||
      std::count_if(desired_state.instances.begin(),
                    desired_state.instances.end(),
                    [&](const naim::InstanceSpec &instance) {
                      return instance.role == naim::InstanceRole::Infer &&
                             instance.plane_name == desired_state.plane_name;
                    }) > 1;
  const bool replica_topology_ready =
      !naim::RuntimeRequiresWorkerTopology(
          desired_state.inference.runtime_engine,
          desired_state.inference.distributed_backend, has_external_replicas) ||
      replica_summary.expected_replica_groups == 0 ||
      (desired_state.inference.runtime_engine == "llama.cpp" &&
               desired_state.inference.distributed_backend == "llama_rpc"
           ? replica_summary.ready_worker_members >=
                 replica_summary.expected_worker_members
           : replica_summary.ready_replica_groups >=
                 replica_summary.expected_replica_groups);
  runtime.launch_ready =
      runtime.gateway_ready &&
      runtime.inference_ready &&
      replica_topology_ready;
  runtime.ready =
      runtime.active_model_ready && runtime.gateway_ready &&
      runtime.inference_ready && runtime.launch_ready;
  return runtime;
}

int InteractionRuntimeSupportService::CountReadyWorkerMembers(
    naim::ControllerStore& store,
    const naim::DesiredState& desired_state,
    const std::function<std::vector<naim::RuntimeProcessStatus>(
        const naim::HostObservation&)>& parse_instance_runtime_statuses) const {
  int ready_workers = 0;
  for (const auto& worker_name : FindWorkerInstanceNames(desired_state)) {
    const auto instance_it = std::find_if(
        desired_state.instances.begin(),
        desired_state.instances.end(),
        [&](const naim::InstanceSpec& instance) {
          return instance.name == worker_name &&
                 instance.role == naim::InstanceRole::Worker;
        });
    if (instance_it == desired_state.instances.end() ||
        instance_it->node_name.empty()) {
      continue;
    }
    const auto observation = store.LoadHostObservation(instance_it->node_name);
    if (!observation.has_value()) {
      continue;
    }
    const auto instance_statuses = parse_instance_runtime_statuses(*observation);
    const auto worker_status =
        FindInstanceRuntimeStatus(instance_statuses, worker_name);
    if (worker_status.has_value() && worker_status->ready) {
      ++ready_workers;
    }
  }
  return ready_workers;
}

}  // namespace naim::controller
