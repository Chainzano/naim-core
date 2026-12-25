#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/runtime/infer_runtime_config.h"
#include "naim/runtime/model_runtime_paths.h"

#include "naim/planning/planner.h"
#include "naim/planning/compose_renderer.h"
#include "naim/state/demo_state.h"
#include "naim/state/plane_request_refused.h"
#include "naim/state/state_json.h"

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

void TestComposeFields() {
  naim::NodeComposePlan plan;
  plan.plane_name = "compose-fields";
  plan.node_name = "test-node";
  naim::ComposeService service;
  service.name = "fixture";
  service.image = "example/fixture:test";
  service.environment["FIXTURE_VALUE"] = "value";
  service.volumes.push_back({"/fixtures/source folder", "/data/target folder", true});
  service.published_ports.push_back({"::1", 18080, 8080});
  plan.services.push_back(std::move(service));

  const auto yaml = naim::RenderComposeYaml(plan);
  Expect(yaml.find(R"(source: "/fixtures/source folder")") != std::string::npos &&
             yaml.find(R"(target: "/data/target folder")") != std::string::npos,
         "Compose should quote valid bind paths that contain spaces");
  Expect(yaml.find(R"(- "[::1]:18080:8080")") != std::string::npos,
         "Compose should bracket an IPv6 host address before the ports");

  const auto expect_refused = [](const naim::NodeComposePlan& invalid,
                                 const std::string& field) {
    try {
      (void)naim::RenderComposeYaml(invalid);
    } catch (const naim::PlaneRequestRefused&) {
      return;
    }
    throw std::runtime_error("Compose should refuse " + field);
  };

  auto invalid_environment = plan;
  invalid_environment.services.front().environment["BAD NAME"] = "value";
  expect_refused(invalid_environment, "an invalid environment key");

  auto invalid_host = plan;
  invalid_host.services.front().published_ports.front().host_ip = "fixture-host";
  expect_refused(invalid_host, "a nonnumeric host IP address");

  auto invalid_bind_source = plan;
  invalid_bind_source.services.front().volumes.front().source = "/fixtures/control\tcharacter";
  expect_refused(invalid_bind_source, "a control character in a bind source");

  auto invalid_bind_target = plan;
  invalid_bind_target.services.front().volumes.front().target = "/data/control\tcharacter";
  expect_refused(invalid_bind_target, "a control character in a bind target");
}

}  // namespace

int compose_renderer_tests() {
  TestComposeFields();

  const auto syslog = naim::ResolveContainerLoggingConfig(
      {}, {{"NAIM_CONTAINER_LOG_DRIVER", "syslog"},
     {"NAIM_CONTAINER_LOG_MAX_SIZE", "1m"}});
  const std::string syslog_yaml = naim::RenderContainerLoggingYaml(syslog, "    ");
  Expect(
    syslog_yaml.find("driver: \"syslog\"") != std::string::npos &&
      syslog_yaml.find("max-size") == std::string::npos,
    "non-file logging drivers should not receive file rotation options");
  Expect(
    naim::RenderContainerLoggingYaml(
      naim::ResolveContainerLoggingConfig(
      {}, {{"NAIM_CONTAINER_LOG_DRIVER", "inherit"}}),
      "    ")
      .empty(),
    "an explicit inherit driver should disable the generated logging block");
  const std::string disabled_logging_yaml = naim::RenderContainerLoggingYaml(
    naim::ResolveContainerLoggingConfig(
      {}, {{"NAIM_CONTAINER_LOG_DRIVER", "none"}}),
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
    selected.services[0].inference_component = naim::InferenceComponent::Model;
    const auto isolated_vulkan = naim::RenderComposeYaml(selected);
    Expect(isolated_vulkan.find("/dev/dri/renderD130:/dev/dri/renderD130") !=
                   std::string::npos &&
               isolated_vulkan.find("user: \"10004:10004\"") != std::string::npos &&
               isolated_vulkan.find("cap_drop: [ALL]") != std::string::npos &&
               isolated_vulkan.find("runtime: nvidia") == std::string::npos,
           "the private model edge must preserve the selected Vulkan devices");
    selected.services[0].device_group_ids = {4444};
    const auto grouped_vulkan = naim::RenderComposeYaml(selected);
    Expect(grouped_vulkan.find("group_add:\n      - \"4444\"") != std::string::npos,
           "the renderer must retain host-admitted hardware groups");
    for (const auto reserved : {0U, 10002U, 10003U, 10004U}) {
      selected.services[0].device_group_ids = {reserved};
      bool refused_group = false;
      try { (void)naim::RenderComposeYaml(selected); }
      catch (const std::invalid_argument&) { refused_group = true; }
      Expect(refused_group, "hardware groups must not grant root or service-key authority");
    }
    selected.services[0].device_group_ids.clear();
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
  infer_service.command = "/runtime/bin/naim-inferctl container-boot --backend llama-server";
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
      R"(command: ["/runtime/bin/naim-inferctl", "container-boot", "--backend", "llama-server"])") !=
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

  const naim::ComposeSettings settings{
    .controller_internal_host = "10.101.21.13", .controller_url = "http://10.101.21.13:18084"};
  auto control_state = naim::BuildDemoState();
  naim::InstanceSpec control_instance;
  control_instance.name = "control-synthetic";
  control_instance.node_name = control_state.nodes.front().name;
  control_instance.role = naim::InstanceRole::Interaction;
  control_instance.environment["NAIM_CONTROLLER_URL"] = "http://controller.internal:18080";
  control_state.instances.push_back(control_instance);
  const auto control_service = [](const auto& values) -> const naim::ComposeService& {
    const auto& services = values.front().services;
    const auto found = std::find_if(services.begin(), services.end(), [](const auto& service) {
      return service.name == "control-synthetic";
    });
    Expect(found != services.end(), "the control service must remain in the plan");
    return *found;
  };
  const auto control_hosts = [&](const auto& values) -> const std::vector<std::string>& {
    return control_service(values).extra_hosts;
  };
  const auto control_url = [&](const auto& values) {
    return control_service(values).environment.at("NAIM_CONTROLLER_URL");
  };
  const auto plans = naim::BuildNodeComposePlans(control_state, settings);
  Expect(!plans.empty(), "planner should render at least one compose plan");
  Expect(!plans.front().services.empty(), "planner should render at least one service");
  const auto& extra_hosts = control_hosts(plans);
  Expect(
    std::find(extra_hosts.begin(), extra_hosts.end(), "controller.internal:10.101.21.13") !=
      extra_hosts.end(),
    "planner should map controller.internal to the configured internal host");
  Expect(control_url(plans) == "http://controller.internal:18084",
         "a remote node should reach the controller at the port of its hostd controller URL");

  const naim::ComposeSettings recovered_settings{
    .controller_internal_host = "127.0.0.1", .controller_url = "http://10.102.0.1:18084"};
  const auto recovered_plans = naim::BuildNodeComposePlans(control_state, recovered_settings);
  const auto& recovered_hosts = control_hosts(recovered_plans);
  Expect(
    std::find(recovered_hosts.begin(), recovered_hosts.end(), "controller.internal:10.102.0.1") !=
      recovered_hosts.end(),
    "planner should recover a remote controller host when the configured alias is loopback");
  Expect(control_url(recovered_plans) == "http://controller.internal:18084",
         "a recovered remote controller host should keep the port of the hostd controller URL");

  const naim::ComposeSettings named_settings{.controller_internal_host = "",
                                             .controller_url = "http://control.example:18084"};
  const auto named_plans = naim::BuildNodeComposePlans(control_state, named_settings);
  const auto& named_hosts = control_hosts(named_plans);
  Expect(std::find(named_hosts.begin(), named_hosts.end(), "controller.internal:host-gateway") !=
           named_hosts.end(),
         "planner should not use a DNS name as the address of an alias");
  Expect(control_url(named_plans) == "http://control.example:18084",
         "a container should find a controller with a DNS name by that name");

  const naim::ComposeSettings local_settings{
    .controller_internal_host = "127.0.0.1", .controller_url = "http://127.0.0.1:18080"};
  const auto local_controller_plans = naim::BuildNodeComposePlans(control_state, local_settings);
  const auto& local_controller_hosts = control_hosts(local_controller_plans);
  Expect(
    std::find(local_controller_hosts.begin(), local_controller_hosts.end(),
              "controller.internal:host-gateway") != local_controller_hosts.end(),
    "planner should map a host-local controller through the container host gateway");
  Expect(control_url(local_controller_plans) == "http://controller.internal:18080",
         "a host-local controller should keep the default controller port");

  struct ControllerAddress {
    std::string internal_host;
    std::string controller_url;
    std::string alias;
    std::string container_url;
  };
  for (const auto& [internal_host, url, alias, container_url] : {
           // The values of installed nodes.
           ControllerAddress{"10.102.0.1", "http://10.102.0.1:18084", "10.102.0.1",
                             "http://controller.internal:18084"},
           ControllerAddress{"192.0.2.80", "http://192.0.2.80:18080", "192.0.2.80",
                             "http://controller.internal:18080"},
           ControllerAddress{"10.101.22.19", "http://10.101.22.19:18080", "10.101.22.19",
                             "http://controller.internal:18080"},
           ControllerAddress{"10.101.22.19", "", "10.101.22.19",
                             "http://controller.internal:18080"},
           ControllerAddress{"", "http://10.101.23.2:28080", "10.101.23.2",
                             "http://controller.internal:28080"},
           // Docker refuses a DNS name as the address of an alias.
           ControllerAddress{"control.example", "http://control.example:18084", "host-gateway",
                             "http://control.example:18084"},
           ControllerAddress{"control.example", "http://10.102.0.1:18084", "10.102.0.1",
                             "http://controller.internal:18084"},
           ControllerAddress{"control.example", "", "host-gateway",
                             "http://control.example:18080"},
           ControllerAddress{"", "http://control.example", "host-gateway",
                             "http://control.example:18080"},
           // The control node and the agent are on one computer.
           ControllerAddress{"", "http://127.0.0.1:18084", "host-gateway",
                             "http://controller.internal:18084"},
           ControllerAddress{"10.101.22.19", "http://localhost:18084", "10.101.22.19",
                             "http://controller.internal:18084"},
           ControllerAddress{"10.101.22.19", "http://127.0.0.1", "10.101.22.19",
                             "http://controller.internal:18080"},
       }) {
    const naim::ComposeSettings address{.controller_internal_host = internal_host,
                                        .controller_url = url};
    const auto address_plans = naim::BuildNodeComposePlans(control_state, address);
    const auto& hosts = control_hosts(address_plans);
    Expect(std::ranges::find(hosts, "controller.internal:" + alias) != hosts.end() &&
               control_url(address_plans) == container_url,
           "wrong address of the controller for internal host '" + internal_host + "' and URL '" +
               url + "': " + control_url(address_plans));
  }

  auto llama_state = naim::BuildDemoState();
  llama_state.inference.runtime_engine = "llama.cpp";
  const auto llama_plans = naim::BuildNodeComposePlans(llama_state, {});
  Expect(!llama_plans.empty(),
         "planner should render a compose plan for llama.cpp demo state");
  const auto infer_it = std::find_if(
    llama_plans.front().services.begin(),
    llama_plans.front().services.end(),
    [](const naim::ComposeService& compose_service) {
      return compose_service.name == "infer-main";
    });
  Expect(infer_it != llama_plans.front().services.end(),
         "planner should include infer service in llama.cpp compose plan");
  Expect(infer_it->gpu_devices.size() == 1 && infer_it->gpu_devices.front() == "0",
         "planner should inherit local worker gpu devices for llama.cpp infer");
  const auto visible_devices = infer_it->environment.find("NVIDIA_VISIBLE_DEVICES");
  Expect(
    visible_devices != infer_it->environment.end() && visible_devices->second == "0",
    "planner should expose inherited gpu devices through NVIDIA_VISIBLE_DEVICES");
  const auto worker_it = std::find_if(
    llama_plans.front().services.begin(),
    llama_plans.front().services.end(),
    [](const naim::ComposeService& compose_service) {
      return compose_service.name == "worker-a";
    });
  Expect(worker_it != llama_plans.front().services.end(),
         "planner should include worker service in llama.cpp compose plan");
  const auto assigned_gpu = worker_it->environment.find("NAIM_GPU_DEVICE");
  Expect(
    assigned_gpu != worker_it->environment.end() && assigned_gpu->second == "0",
    "planner should preserve assigned host gpu through NAIM_GPU_DEVICE");

  constexpr std::string_view direct_model_path = "/models/reference.gguf";
  auto reference_state = llama_state;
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
  const auto reference_plans = naim::BuildNodeComposePlans(reference_state, {});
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
  const auto local_reference_plans = naim::BuildNodeComposePlans(local_reference_state, {});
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
  const auto vllm_plans = naim::BuildNodeComposePlans(vllm_state, {});
  const auto vllm_infer_it = std::find_if(
    vllm_plans.front().services.begin(),
    vllm_plans.front().services.end(),
    [](const naim::ComposeService& compose_service) {
      return compose_service.name == "infer-main";
    });
  Expect(vllm_infer_it != vllm_plans.front().services.end(),
         "planner should include infer service in vllm compose plan");
  Expect(vllm_infer_it->shm_size == "1g",
         "single-GPU vllm infer should have enough shared memory for the engine");
  Expect(vllm_infer_it->gpu_devices.size() == 1 && vllm_infer_it->gpu_devices.front() == "0",
         "planner should inherit local worker gpu devices for vllm infer");
  const auto vllm_visible_devices = vllm_infer_it->environment.find("NVIDIA_VISIBLE_DEVICES");
  Expect(
    vllm_visible_devices != vllm_infer_it->environment.end() &&
      vllm_visible_devices->second == "0",
    "planner should expose vllm inherited gpu devices through NVIDIA_VISIBLE_DEVICES");
  auto multi_gpu_vllm_state = vllm_state;
  multi_gpu_vllm_state.inference.tensor_parallel_size = 2;
  const auto multi_gpu_vllm_plans = naim::BuildNodeComposePlans(multi_gpu_vllm_state, {});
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
  const auto updated_vllm_plans = naim::BuildNodeComposePlans(updated_vllm_state, {});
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

  // Existing ordinary services retain their controller mesh and authority.
  naim::NodeComposePlan voice_plan;
  voice_plan.plane_name = "plane-a";
  voice_plan.node_name = "node-a";
  naim::ComposeService ordinary;
  ordinary.name = "ordinary";
  ordinary.image = "example/runtime";
  ordinary.privileged = true;
  ordinary.environment["NAIM_VOICE_MAKER_COMPONENT"] = "model";
  ordinary.labels["naim.voice.component"] = "model";
  voice_plan.services.push_back(ordinary);
  const auto ordinary_yaml = naim::RenderComposeYaml(voice_plan);
  Expect(ordinary_yaml.find("name: naim-plane-a-mesh") != std::string::npos &&
             ordinary_yaml.find("privileged: true") != std::string::npos &&
             ordinary_yaml.find("voice-model:") == std::string::npos &&
             ordinary_yaml.find("cap_drop") == std::string::npos,
         "caller labels and environment must not classify a voice component or change ordinary routes");
  naim::ComposeService gateway;
  gateway.name = "voice-maker";
  gateway.image = "example/voice";
  gateway.voice_maker_component = naim::VoiceMakerComponent::Gateway;
  naim::ComposeService model = gateway;
  model.name = "voice-maker-model";
  model.voice_maker_component = naim::VoiceMakerComponent::Model;
  voice_plan.services.push_back(gateway);
  voice_plan.services.push_back(model);
  const auto voice_yaml = naim::RenderComposeYaml(voice_plan);
  Expect(CountOccurrences(voice_yaml, "cap_drop: [ALL]") == 2 &&
             CountOccurrences(voice_yaml, "dns: [127.0.0.1]") == 2 &&
             voice_yaml.find("name: naim-plane-a-voice-model-private-mesh-v1") != std::string::npos,
         "only trusted voice components use the model boundary and fixed resolver");
  const auto model_yaml = voice_yaml.substr(voice_yaml.find("  voice-maker-model:"));
  Expect(model_yaml.find("networks:\n      voice-model: {}\n") != std::string::npos &&
             model_yaml.find("        aliases:") == std::string::npos,
         "the model component must not join the serving mesh");
  for (const auto* source : {"/", "/proc/1/root", "/sys/fs/cgroup", "/dev/shm/private",
                             "/run/secrets", "/var/run/docker.sock", "/data/../dev/shm",
                             "relative/model"}) {
    auto unsafe = voice_plan;
    unsafe.services.back().volumes.push_back({source, "/data", false});
    bool rejected = false;
    try { (void)naim::RenderComposeYaml(unsafe); }
    catch (const std::invalid_argument&) { rejected = true; }
    Expect(rejected, "voice host mounts must reject protected descendants before host alias admission");
  }
  auto unsafe = voice_plan;
  unsafe.services.back().privileged = true;
  bool rejected = false;
  try { (void)naim::RenderComposeYaml(unsafe); }
  catch (const std::invalid_argument&) { rejected = true; }
  Expect(rejected, "typed voice components must reject privileged execution");

  auto split_state = naim::BuildDemoState();
  split_state.inference.distributed_backend = "local";
  split_state.inference.enable_expert_parallel = true;
  split_state.inference.enable_prefix_caching = true;
  split_state.inference.prefix_match_unit = 16;
  split_state.inference.compilation_config_json = R"({"mode":1})";
  for (auto& instance : split_state.instances) {
    if (instance.role == naim::InstanceRole::Infer) {
      instance.memory_limit_mb = 32768;
      instance.memory_swap_limit_mb = 34816;
    }
  }
  naim::InstanceSpec voice_instance;
  voice_instance.name = "voice-synthetic";
  voice_instance.node_name = split_state.nodes.front().name;
  voice_instance.role = naim::InstanceRole::VoiceMaker;
  voice_instance.image = "example/voice:synthetic";
  voice_instance.command = "untrusted-entrypoint";
  voice_instance.gpu_device = "0";
  voice_instance.environment["NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE"] = "/foreign/key";
  voice_instance.published_ports.push_back({"127.0.0.1", 55123, 18150});
  split_state.instances.push_back(voice_instance);
  auto caller_state = nlohmann::json::parse(naim::SerializeDesiredStateJson(split_state));
  for (auto& instance : caller_state["instances"]) {
    instance["device_group_ids"] = {0, 10002, 4444};
    instance["environment"]["NAIM_DEVICE_GROUP_IDS"] = "0,10002,4444";
  }
  const auto caller_plans = naim::BuildNodeComposePlans(
      naim::DeserializeDesiredStateJson(caller_state.dump()), {});
  for (const auto& caller_plan : caller_plans) {
    for (const auto& service : caller_plan.services) {
      Expect(service.device_group_ids.empty(),
             "serialized instance fields and environment must not admit hardware groups");
    }
  }
  const auto split_plans = naim::BuildNodeComposePlans(split_state, {});
  const auto& split_plan = *std::find_if(split_plans.begin(), split_plans.end(), [&](const auto& value) {
    return value.node_name == voice_instance.node_name;
  });
  const auto& public_voice = *std::find_if(split_plan.services.begin(), split_plan.services.end(), [](const auto& value) {
    return value.name == "voice-synthetic";
  });
  const auto& private_voice = *std::find_if(split_plan.services.begin(), split_plan.services.end(), [](const auto& value) {
    return value.name == "voice-synthetic-model";
  });
  Expect(public_voice.voice_maker_component == naim::VoiceMakerComponent::Gateway &&
             private_voice.voice_maker_component == naim::VoiceMakerComponent::Model,
         "the trusted role must produce both managed voice services");
  Expect(!public_voice.gpu_device.has_value() && private_voice.gpu_device == voice_instance.gpu_device,
         "GPU authority must remain only on the model service");
  Expect(public_voice.volumes.size() == 1 && public_voice.volumes.front().read_only &&
             public_voice.volumes.front().source == "/etc/naim/voice-maker/" + split_state.plane_name + "/active" &&
             private_voice.volumes.size() == 1 &&
             private_voice.volumes.front().source ==
                 "/var/lib/naim-node/model-runtime-data/" + split_state.plane_name + "/voice-synthetic" &&
             !private_voice.environment.contains("NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE"),
         "only the trusted gateway may receive the exact plane key mount");
  Expect(public_voice.command == "python3 /runtime/voice-maker/gateway.py" &&
             private_voice.command == "python3 /runtime/voice-maker/entrypoint.py" &&
             public_voice.depends_on == std::vector<std::string>{private_voice.name} &&
             private_voice.published_ports.empty() && public_voice.published_ports.size() == 1,
         "one compose lifecycle must preserve the public identity without publishing model ports");
  const auto repeated_split = naim::BuildNodeComposePlans(split_state, {});
  const auto repeated_plan = std::find_if(repeated_split.begin(), repeated_split.end(), [&](const auto& value) {
    return value.node_name == split_plan.node_name;
  });
  Expect(naim::RenderComposeYaml(split_plan) == naim::RenderComposeYaml(*repeated_plan),
         "repeated planning must be stable");
  split_state.instances.pop_back();
  for (const auto& stopped : naim::BuildNodeComposePlans(split_state, {})) {
    Expect(std::none_of(stopped.services.begin(), stopped.services.end(), [](const auto& value) {
             return value.name == "voice-synthetic" || value.name == "voice-synthetic-model";
           }), "removal must remove both services from the same compose project");
  }
  const auto& brain = *std::find_if(split_plan.services.begin(), split_plan.services.end(), [](const auto& value) {
    return value.inference_component == naim::InferenceComponent::Model;
  });
  naim::NodeComposePlan only_brain;
  only_brain.plane_name = split_state.plane_name;
  only_brain.node_name = split_plan.node_name;
  only_brain.services = {brain};
  for (const auto& seed : split_plan.model_control_seeds) {
    Expect(seed.target_root == naim::ModelRuntimePaths{}.ControlRoot(split_state.plane_name) &&
               seed.active_model_json.empty(),
           "only hostd bootstrap may attach a current selected-model receipt to the plan");
    for (const auto& [name, body] : seed.runtime_configs) {
      auto canonical = nlohmann::json::parse(naim::RenderInferRuntimeConfigJsonForInstance(split_state, name));
      canonical["control"]["controller_url"] = "http://127.0.0.1:1";
      canonical["inference"]["model_cache_dir"] = "/naim/private/model-cache";
      canonical["inference"]["gguf_cache_dir"] = "/naim/private/gguf-cache";
      canonical["inference"]["infer_log_dir"] = "/naim/private/infer-logs";
      canonical["inference"]["runtime_log_dir"] = "/naim/private/infer-logs";
      Expect(canonical == nlohmann::json::parse(body),
             "all model, generation, GPU, protocol and thinking fields must match the admitted plan");
    }
  }
  Expect(std::none_of(brain.volumes.begin(), brain.volumes.end(), [&](const auto& volume) {
           return std::any_of(split_state.disks.begin(), split_state.disks.end(), [&](const auto& disk) {
             return disk.kind == naim::DiskKind::PlaneShared && volume.source == disk.host_path;
           });
         }), "the model must not mount a whole shared disk or its controller snapshot");
  Expect(brain.memory_limit_mb == 32768 && brain.memory_swap_limit_mb == 34816 &&
             brain.gpu_backend == split_state.inference.gpu_backend,
         "the private model edge must preserve current memory and GPU selection");
  const auto brain_yaml = naim::RenderComposeYaml(only_brain);
  const auto brain_service = brain_yaml.substr(0, brain_yaml.find("\nnetworks:\n"));
  Expect(brain_service.find("      inference-model: {}") != std::string::npos &&
             brain_service.find("      plane-mesh:") == std::string::npos &&
             brain_service.find("user: \"10004:10004\"") != std::string::npos &&
             brain_service.find("cap_drop: [ALL]") != std::string::npos,
         "inference must have only its model network and no Linux capabilities");
  auto public_rpc = only_brain;
  public_rpc.services.front().published_ports = {{"0.0.0.0", 50052, 50052}};
  rejected = false;
  try { (void)naim::RenderComposeYaml(public_rpc); }
  catch (const std::invalid_argument&) { rejected = true; }
  Expect(rejected, "an unauthenticated public RPC port must not bypass the model boundary");
  Expect(brain.environment.at("HF_HUB_OFFLINE") == "1" && brain.extra_hosts.empty(),
         "the actual inference role must run offline without a host-gateway alias");

  std::cout << "compose renderer tests passed\n";
  return 0;

}
