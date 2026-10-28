#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "naim/planning/planner.h"
#include "naim/planning/compose_renderer.h"
#include "naim/state/demo_state.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::size_t CountOccurrences(const std::string& text, const std::string& pattern) {
  std::size_t count = 0;
  std::size_t position = 0;
  while ((position = text.find(pattern, position)) != std::string::npos) {
    ++count;
    position += pattern.size();
  }
  return count;
}

}  // namespace

int compose_renderer_tests() {
  const auto syslog = naim::ResolveContainerLoggingConfig(
    {{"NAIM_CONTAINER_LOG_DRIVER", "syslog"},
     {"NAIM_CONTAINER_LOG_MAX_SIZE", "1m"}});
  const std::string syslog_yaml = naim::RenderContainerLoggingYaml(syslog, "    ");
  Expect(
    syslog_yaml.find("driver: \"syslog\"") != std::string::npos &&
      syslog_yaml.find("max-size") == std::string::npos,
    "non-file logging drivers should not receive file rotation options");
  Expect(
    naim::RenderContainerLoggingYaml(
      naim::ResolveContainerLoggingConfig({{"NAIM_CONTAINER_LOG_DRIVER", "inherit"}}),
      "    ")
      .empty(),
    "an explicit inherit driver should disable the generated logging block");
  const std::string disabled_logging_yaml = naim::RenderContainerLoggingYaml(
    naim::ResolveContainerLoggingConfig({{"NAIM_CONTAINER_LOG_DRIVER", "none"}}),
    "    ");
  Expect(
    disabled_logging_yaml.find("driver: \"none\"") != std::string::npos &&
      disabled_logging_yaml.find("options:") == std::string::npos,
    "the Docker none driver should disable container output without file options");

  naim::NodeComposePlan plan;
  plan.plane_name = "plane-a";
  plan.node_name = "local-hostd";
  const auto empty_yaml = naim::RenderComposeYaml(plan);
  Expect(empty_yaml.find("services: {}\n") != std::string::npos &&
             empty_yaml.find("name: naim-plane-a-local-hostd\n") != std::string::npos,
         "empty stop plans must preserve the project identity and an empty services map");

  {
    naim::ComposeService vulkan;
    vulkan.name = "vulkan-worker";
    vulkan.image = "example/vulkan-worker:test";
    vulkan.gpu_backend = "vulkan";
    vulkan.gpu_devices = {"/dev/dri/renderD130", "/dev/dri/renderD132"};
    naim::NodeComposePlan selected;
    selected.plane_name = "vulkan-plane";
    selected.node_name = "amd-host";
    selected.services.push_back(vulkan);
    const auto limited = naim::RenderComposeYaml(selected);
    Expect(limited.find("/dev/dri/renderD130:/dev/dri/renderD130") !=
                   std::string::npos &&
               limited.find("/dev/dri/renderD132:/dev/dri/renderD132") !=
                   std::string::npos,
           "Vulkan did not expose its selected render devices");
    Expect(limited.find("runtime: nvidia") == std::string::npos &&
               limited.find("driver: nvidia") == std::string::npos &&
               limited.find("/dev/kfd") == std::string::npos &&
               limited.find("/dev/dri:/dev/dri") == std::string::npos &&
               limited.find("privileged: true") == std::string::npos,
           "Vulkan exposed an unrelated device or privileged runtime");
    selected.services[0].gpu_devices = {"/dev/sda"};
    bool refused = false;
    try {
      (void)naim::RenderComposeYaml(selected);
    } catch (const std::invalid_argument&) {
      refused = true;
    }
    Expect(refused, "Vulkan accepted an arbitrary host device");
    selected.services[0].gpu_devices = {"0"};
    selected.services[0].use_nvidia_runtime = true;
    const auto nvidia_vulkan = naim::RenderComposeYaml(selected);
    Expect(nvidia_vulkan.find("driver: nvidia") != std::string::npos &&
               nvidia_vulkan.find("device_ids: [\"0\"]") != std::string::npos,
           "Vulkan NVIDIA device requests lost their explicit selection");
  }

  naim::ComposeService service;
  service.name = "worker-a";
  service.image = "example/worker:dev";
  service.command = "/runtime/bin/naim-workerd";
  service.memory_limit_mb = 65536;
  service.memory_swap_limit_mb = 69632;
  service.use_nvidia_runtime = true;
  service.gpu_devices = {"0", "2", "3", "0"};
  service.network_aliases = {"worker-short", "worker-a"};
  service.healthcheck = "CMD-SHELL test -f /tmp/naim-ready";
  service.environment["NAIM_WEBGATEWAY_POLICY_JSON"] =
    R"({"blocked_domains":["localhost","127.0.0.1","internal"],"browser_session_enabled":true})";
  service.environment["NAIM_CONTAINER_LOG_DRIVER"] = "local";
  service.environment["NAIM_CONTAINER_LOG_MAX_SIZE"] = "20m";
  service.environment["NAIM_CONTAINER_LOG_MAX_FILE"] = "5";
  service.environment["NAIM_CONTAINER_LOG_COMPRESS"] = "true";
  plan.services.push_back(std::move(service));

  const std::string yaml = naim::RenderComposeYaml(plan);
  Expect(yaml.find("mem_limit: 65536m") != std::string::npos &&
             yaml.find("memswap_limit: 69632m") != std::string::npos,
         "compose renderer should set RAM and combined RAM plus swap limits");
  Expect(
    yaml.find("device_ids: [\"0\", \"2\", \"3\"]") != std::string::npos,
    "compose renderer should deduplicate repeated gpu device ids");
  Expect(
    yaml.find("device_ids: [\"0\", \"2\", \"3\", \"0\"]") == std::string::npos,
    "compose renderer should not emit duplicate gpu device ids");
  Expect(
    yaml.find(
      R"(NAIM_WEBGATEWAY_POLICY_JSON: "{\"blocked_domains\":[\"localhost\",\"127.0.0.1\",\"internal\"],\"browser_session_enabled\":true}")") !=
      std::string::npos,
    "compose renderer should escape JSON-valued env vars");
  Expect(
    yaml.find(R"(command: ["/runtime/bin/naim-workerd"])") != std::string::npos,
    "compose renderer should keep single-token commands as a single array element");
  Expect(
    yaml.find("logging:\n      driver: \"local\"\n") != std::string::npos &&
      yaml.find("max-size: \"20m\"") != std::string::npos &&
      yaml.find("max-file: \"5\"") != std::string::npos &&
      yaml.find("compress: \"true\"") != std::string::npos,
    "compose renderer should apply configurable bounded container logging");
  Expect(
    yaml.find("          - worker-short\n") != std::string::npos,
    "compose renderer should emit additional network aliases");
  Expect(
    yaml.find("          - worker-a\n          - worker-a\n") == std::string::npos,
    "compose renderer should not duplicate the service name as an alias");

  naim::ComposeService infer_service;
  infer_service.name = "infer-a";
  infer_service.image = "example/infer:dev";
  infer_service.command = "/runtime/bin/naim-inferctl container-boot --backend llama-rpc-head";
  infer_service.healthcheck = "NONE";
  infer_service.healthcheck_interval_sec = 7;
  infer_service.healthcheck_timeout_sec = 3;
  infer_service.healthcheck_retries = 42;
  infer_service.healthcheck_start_period_sec = 60;
  plan.services.push_back(std::move(infer_service));

  naim::ComposeService browsing_service;
  browsing_service.name = "webgateway-a";
  browsing_service.image = "example/webgateway:dev";
  browsing_service.command = "/runtime/bin/naim-webgatewayd";
  browsing_service.privileged = true;
  browsing_service.healthcheck = "NONE";
  plan.services.push_back(std::move(browsing_service));

  const std::string yaml_with_infer = naim::RenderComposeYaml(plan);
  Expect(
    CountOccurrences(yaml_with_infer, "logging:\n      driver: \"local\"\n") == 3,
    "compose renderer should bound logs for every service by default");
  Expect(
    yaml_with_infer.find(
      R"(command: ["/runtime/bin/naim-inferctl", "container-boot", "--backend", "llama-rpc-head"])") !=
      std::string::npos,
    "compose renderer should split command strings with arguments into compose array tokens");
  Expect(
    yaml_with_infer.find("privileged: true") != std::string::npos,
    "compose renderer should emit privileged mode for services that require it");
  Expect(
    yaml_with_infer.find("interval: 7s") != std::string::npos &&
      yaml_with_infer.find("timeout: 3s") != std::string::npos &&
      yaml_with_infer.find("retries: 42") != std::string::npos &&
      yaml_with_infer.find("start_period: 60s") != std::string::npos,
    "compose renderer should use service-specific healthcheck timing");

#if defined(_WIN32)
  _putenv_s("NAIM_CONTROLLER_INTERNAL_HOST", "10.101.21.13");
  _putenv_s("NAIM_HOSTD_CONTROLLER_URL", "http://10.101.21.13:18084");
#else
  setenv("NAIM_CONTROLLER_INTERNAL_HOST", "10.101.21.13", 1);
  setenv("NAIM_HOSTD_CONTROLLER_URL", "http://10.101.21.13:18084", 1);
#endif
  const auto plans = naim::BuildNodeComposePlans(naim::BuildDemoState());
  Expect(!plans.empty(), "planner should render at least one compose plan");
  Expect(!plans.front().services.empty(), "planner should render at least one service");
  const auto& extra_hosts = plans.front().services.front().extra_hosts;
  Expect(
    std::find(extra_hosts.begin(), extra_hosts.end(), "controller.internal:10.101.21.13") !=
      extra_hosts.end(),
    "planner should map controller.internal to the configured internal host");

#if defined(_WIN32)
  _putenv_s("NAIM_CONTROLLER_INTERNAL_HOST", "127.0.0.1");
  _putenv_s("NAIM_HOSTD_CONTROLLER_URL", "http://10.102.0.1:18084");
#else
  setenv("NAIM_CONTROLLER_INTERNAL_HOST", "127.0.0.1", 1);
  setenv("NAIM_HOSTD_CONTROLLER_URL", "http://10.102.0.1:18084", 1);
#endif
  const auto recovered_plans = naim::BuildNodeComposePlans(naim::BuildDemoState());
  const auto& recovered_hosts = recovered_plans.front().services.front().extra_hosts;
  Expect(
    std::find(recovered_hosts.begin(), recovered_hosts.end(), "controller.internal:10.102.0.1") !=
      recovered_hosts.end(),
    "planner should recover a remote controller host when the configured alias is loopback");

#if defined(_WIN32)
  _putenv_s("NAIM_CONTROLLER_INTERNAL_HOST", "127.0.0.1");
  _putenv_s("NAIM_HOSTD_CONTROLLER_URL", "http://127.0.0.1:18080");
#else
  setenv("NAIM_CONTROLLER_INTERNAL_HOST", "127.0.0.1", 1);
  setenv("NAIM_HOSTD_CONTROLLER_URL", "http://127.0.0.1:18080", 1);
#endif
  const auto local_controller_plans = naim::BuildNodeComposePlans(naim::BuildDemoState());
  const auto& local_controller_hosts =
    local_controller_plans.front().services.front().extra_hosts;
  Expect(
    std::find(local_controller_hosts.begin(), local_controller_hosts.end(),
              "controller.internal:host-gateway") != local_controller_hosts.end(),
    "planner should map a host-local controller through the container host gateway");

  auto llama_rpc_state = naim::BuildDemoState();
  llama_rpc_state.inference.runtime_engine = "llama.cpp";
  llama_rpc_state.inference.distributed_backend = "llama_rpc";
  const auto llama_rpc_plans = naim::BuildNodeComposePlans(llama_rpc_state);
  Expect(!llama_rpc_plans.empty(),
         "planner should render a compose plan for llama-rpc demo state");
  const auto infer_it = std::find_if(
    llama_rpc_plans.front().services.begin(),
    llama_rpc_plans.front().services.end(),
    [](const naim::ComposeService& compose_service) {
      return compose_service.name == "infer-main";
    });
  Expect(infer_it != llama_rpc_plans.front().services.end(),
         "planner should include infer service in llama-rpc compose plan");
  Expect(infer_it->gpu_devices.size() == 1 && infer_it->gpu_devices.front() == "0",
         "planner should inherit local worker gpu devices for llama-rpc infer");
  const auto visible_devices = infer_it->environment.find("NVIDIA_VISIBLE_DEVICES");
  Expect(
    visible_devices != infer_it->environment.end() && visible_devices->second == "0",
    "planner should expose inherited gpu devices through NVIDIA_VISIBLE_DEVICES");
  const auto worker_it = std::find_if(
    llama_rpc_plans.front().services.begin(),
    llama_rpc_plans.front().services.end(),
    [](const naim::ComposeService& compose_service) {
      return compose_service.name == "worker-a";
    });
  Expect(worker_it != llama_rpc_plans.front().services.end(),
         "planner should include worker service in llama-rpc compose plan");
  const auto assigned_gpu = worker_it->environment.find("NAIM_GPU_DEVICE");
  Expect(
    assigned_gpu != worker_it->environment.end() && assigned_gpu->second == "0",
    "planner should preserve assigned host gpu through NAIM_GPU_DEVICE");

  constexpr std::string_view direct_model_path = "/models/reference.gguf";
  auto reference_state = llama_rpc_state;
  reference_state.bootstrap_model = naim::BootstrapModelSpec{};
  reference_state.bootstrap_model->model_id = "reference-model";
  reference_state.bootstrap_model->materialization_mode = "reference";
  reference_state.bootstrap_model->local_path = std::string(direct_model_path);
  auto app_instance = reference_state.instances.front();
  app_instance.name = "app-reference-test";
  app_instance.role = naim::InstanceRole::App;
  app_instance.image = "naim/app-runtime:test";
  app_instance.private_disk_name.clear();
  reference_state.instances.push_back(std::move(app_instance));
  const auto reference_plans = naim::BuildNodeComposePlans(reference_state);
  const auto node_a_plan = std::find_if(
    reference_plans.begin(),
    reference_plans.end(),
    [](const naim::NodeComposePlan& plan) { return plan.node_name == "node-a"; });
  Expect(node_a_plan != reference_plans.end(),
         "planner should include the reference-model node");
  const auto has_direct_model_mount = [&](const naim::NodeComposePlan& node_plan,
                                          const std::string& service_name) {
    const auto service = std::find_if(
      node_plan.services.begin(),
      node_plan.services.end(),
      [&](const naim::ComposeService& candidate) {
        return candidate.name == service_name;
      });
    Expect(service != node_plan.services.end(),
           "planner should include service " + service_name);
    return std::any_of(
      service->volumes.begin(),
      service->volumes.end(),
      [&](const naim::ComposeVolume& volume) {
        return volume.source == direct_model_path &&
               volume.target == direct_model_path && volume.read_only;
      });
  };
  Expect(has_direct_model_mount(*node_a_plan, "infer-main"),
         "reference-model infer should receive the direct model mount");
  Expect(has_direct_model_mount(*node_a_plan, "worker-a"),
         "reference-model worker should receive the direct model mount");
  Expect(!has_direct_model_mount(*node_a_plan, "app-reference-test"),
         "non-inference services must not pin the direct model file");

  auto local_reference_state = reference_state;
  local_reference_state.inference.distributed_backend = "local";
  const auto local_reference_plans = naim::BuildNodeComposePlans(local_reference_state);
  const auto local_node_plan = std::find_if(
      local_reference_plans.begin(), local_reference_plans.end(),
      [](const naim::NodeComposePlan& plan) { return plan.node_name == "node-a"; });
  Expect(local_node_plan != local_reference_plans.end(),
         "planner should include the local reference-model node");
  Expect(has_direct_model_mount(*local_node_plan, "infer-main"),
         "local llama infer should receive the direct model mount");
  Expect(has_direct_model_mount(*local_node_plan, "worker-a"),
         "local llama worker should receive the direct model mount");

  auto vllm_state = naim::BuildDemoState();
  vllm_state.inference.runtime_engine = "vllm";
  vllm_state.inference.distributed_backend = "mp";
  vllm_state.inference.tensor_parallel_size = 1;
  const auto vllm_plans = naim::BuildNodeComposePlans(vllm_state);
  const auto vllm_infer_it = std::find_if(
    vllm_plans.front().services.begin(),
    vllm_plans.front().services.end(),
    [](const naim::ComposeService& compose_service) {
      return compose_service.name == "infer-main";
    });
  Expect(vllm_infer_it != vllm_plans.front().services.end(),
         "planner should include infer service in vllm compose plan");
  Expect(!vllm_infer_it->shm_size.has_value(),
         "single-GPU vllm infer should keep the default shared-memory size");
  Expect(vllm_infer_it->gpu_devices.size() == 1 && vllm_infer_it->gpu_devices.front() == "0",
         "planner should inherit local worker gpu devices for vllm infer");
  const auto vllm_visible_devices = vllm_infer_it->environment.find("NVIDIA_VISIBLE_DEVICES");
  Expect(
    vllm_visible_devices != vllm_infer_it->environment.end() &&
      vllm_visible_devices->second == "0",
    "planner should expose vllm inherited gpu devices through NVIDIA_VISIBLE_DEVICES");
  auto multi_gpu_vllm_state = vllm_state;
  multi_gpu_vllm_state.inference.tensor_parallel_size = 2;
  const auto multi_gpu_vllm_plans = naim::BuildNodeComposePlans(multi_gpu_vllm_state);
  const auto multi_gpu_vllm_infer_it = std::find_if(
    multi_gpu_vllm_plans.front().services.begin(),
    multi_gpu_vllm_plans.front().services.end(),
    [](const naim::ComposeService& compose_service) {
      return compose_service.name == "infer-main";
    });
  Expect(multi_gpu_vllm_infer_it != multi_gpu_vllm_plans.front().services.end() &&
           multi_gpu_vllm_infer_it->shm_size == "1g",
         "multi-GPU vllm infer should have enough shared memory for multiprocessing");
  Expect(naim::RenderComposeYaml(multi_gpu_vllm_plans.front()).find("shm_size: 1g") !=
           std::string::npos,
         "compose should render the multi-GPU vllm shared-memory size");
  const auto vllm_config_digest =
    vllm_infer_it->labels.find("io.naim.runtime-config-sha256");
  Expect(
    vllm_config_digest != vllm_infer_it->labels.end() &&
      vllm_config_digest->second.size() == 64,
    "planner should bind infer compose identity to its runtime configuration");
  auto updated_vllm_state = vllm_state;
  updated_vllm_state.inference.gpu_memory_utilization = 0.68;
  const auto updated_vllm_plans = naim::BuildNodeComposePlans(updated_vllm_state);
  const auto updated_vllm_infer_it = std::find_if(
    updated_vllm_plans.front().services.begin(),
    updated_vllm_plans.front().services.end(),
    [](const naim::ComposeService& compose_service) {
      return compose_service.name == "infer-main";
    });
  Expect(
    updated_vllm_infer_it != updated_vllm_plans.front().services.end() &&
      updated_vllm_infer_it->labels.at("io.naim.runtime-config-sha256") !=
        vllm_config_digest->second,
    "runtime-only changes should alter infer compose identity and trigger recreation");

#if defined(_WIN32)
  _putenv_s("NAIM_CONTROLLER_INTERNAL_HOST", "");
  _putenv_s("NAIM_HOSTD_CONTROLLER_URL", "");
#else
  unsetenv("NAIM_CONTROLLER_INTERNAL_HOST");
  unsetenv("NAIM_HOSTD_CONTROLLER_URL");
#endif

  std::cout << "compose renderer tests passed\n";
  return 0;

}
