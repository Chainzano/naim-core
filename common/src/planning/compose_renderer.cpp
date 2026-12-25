#include "naim/planning/compose_renderer.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "naim/state/plane_field_checks.h"
#include "naim/state/plane_request_refused.h"

namespace naim {

namespace {

const std::regex kDrmRenderNode("/dev/dri/renderD[0-9]+");
const std::regex kNvidiaDevice("([0-9]+|GPU-[A-Fa-f0-9-]+)");
bool IsForbiddenVoiceMount(const std::string& source) {
  const auto path = std::filesystem::path(source).lexically_normal();
  // Compose describes the Linux node even when the planner runs on Windows.
  // A Linux root has no Windows drive or UNC server.
  if (!source.starts_with('/') || path.has_root_name() || path == "/") return true;
#if defined(_WIN32)
  if (source.find('\\') != std::string::npos) return true;
#endif
  for (const auto* root : {"/proc", "/sys", "/dev", "/run", "/var/run"}) {
    const auto relative = path.lexically_relative(root);
    if (!relative.empty() && *relative.begin() != "..") return true;
  }
  return source.find("docker.sock") != std::string::npos ||
         source.find("containerd.sock") != std::string::npos;
}

std::string EscapeYamlDoubleQuoted(const std::string& value) {
  std::string escaped;
  escaped.reserve(value.size());
  for (const char ch : value) {
    switch (ch) {
    case '\\':
      escaped += "\\\\";
      break;
    case '"':
      escaped += "\\\"";
      break;
    case '\n':
      escaped += "\\n";
      break;
    case '\r':
      escaped += "\\r";
      break;
    case '\t':
      escaped += "\\t";
      break;
    default:
      escaped.push_back(ch);
      break;
    }
  }
  return escaped;
}

std::string BindPath(const std::string& path) {
  if (path.empty() || HasPlaneControl(path))
    throw PlaneRequestRefused("invalid Compose bind path");
  std::string quoted = "\"";
  // Compose expands dollar signs even inside double quotes.
  for (const char ch : EscapeYamlDoubleQuoted(path)) {
    if (ch == '$') quoted += '$';
    quoted += ch;
  }
  return quoted + '"';
}

void RenderKeyValueMap(
  std::ostringstream& out,
  const std::string& indent,
  const std::map<std::string, std::string>& values) {
  for (const auto& [key, value] : values) {
    if (key.empty() || key.find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") != std::string::npos)
      throw PlaneRequestRefused("invalid Compose mapping key");
    out << indent << key << ": \"" << EscapeYamlDoubleQuoted(value) << "\"\n";
  }
}

void RenderHealthcheckTest(
  std::ostringstream& out,
  const std::string& indent,
  const std::string& healthcheck) {
  constexpr std::string_view kCmdShellPrefix = "CMD-SHELL ";
  constexpr std::string_view kCmdPrefix = "CMD ";
  constexpr std::string_view kNone = "NONE";

  if (healthcheck == kNone) {
    out << indent << "test: [\"NONE\"]\n";
    return;
  }

  if (healthcheck.rfind(std::string(kCmdShellPrefix), 0) == 0) {
    out << indent << "test: [\"CMD-SHELL\", \""
        << EscapeYamlDoubleQuoted(healthcheck.substr(kCmdShellPrefix.size())) << "\"]\n";
    return;
  }

  if (healthcheck.rfind(std::string(kCmdPrefix), 0) == 0) {
    out << indent << "test: [\"CMD\", \"" << EscapeYamlDoubleQuoted(healthcheck.substr(kCmdPrefix.size()))
    << "\"]\n";
    return;
  }

  out << indent << "test: [\"CMD-SHELL\", \"" << EscapeYamlDoubleQuoted(healthcheck) << "\"]\n";
}

void RenderHealthcheckTiming(
  std::ostringstream& out,
  const std::string& indent,
  const ComposeService& service) {
  out << indent << "interval: " << std::max(1, service.healthcheck_interval_sec) << "s\n";
  out << indent << "timeout: " << std::max(1, service.healthcheck_timeout_sec) << "s\n";
  out << indent << "retries: " << std::max(1, service.healthcheck_retries) << "\n";
  if (service.healthcheck_start_period_sec > 0) {
    out << indent << "start_period: " << service.healthcheck_start_period_sec << "s\n";
  }
}

std::vector<std::string> UniqueGpuDevices(
  const std::vector<std::string>& gpu_devices) {
  std::vector<std::string> result;
  result.reserve(gpu_devices.size());
  for (const auto& gpu_device : gpu_devices) {
    if (std::find(result.begin(), result.end(), gpu_device) != result.end()) {
      continue;
    }
    result.push_back(gpu_device);
  }
  return result;
}

std::vector<std::string> SplitCommandTokens(const std::string& command) {
  std::vector<std::string> tokens;
  std::string current;
  bool in_single_quotes = false;
  bool in_double_quotes = false;
  bool escape_next = false;

  for (const char ch : command) {
    if (escape_next) {
      current.push_back(ch);
      escape_next = false;
      continue;
    }

    if (ch == '\\' && !in_single_quotes) {
      escape_next = true;
      continue;
    }

    if (ch == '\'' && !in_double_quotes) {
      in_single_quotes = !in_single_quotes;
      continue;
    }

    if (ch == '"' && !in_single_quotes) {
      in_double_quotes = !in_double_quotes;
      continue;
    }

    if (!in_single_quotes && !in_double_quotes &&
        std::isspace(static_cast<unsigned char>(ch)) != 0) {
      if (!current.empty()) {
        tokens.push_back(current);
        current.clear();
      }
      continue;
    }

    current.push_back(ch);
  }

  if (escape_next) {
    current.push_back('\\');
  }
  if (!current.empty()) {
    tokens.push_back(std::move(current));
  }
  if (tokens.empty() && !command.empty()) {
    tokens.push_back(command);
  }
  return tokens;
}

void RenderCommand(
  std::ostringstream& out,
  const std::string& indent,
  const std::string& command) {
  const auto tokens = SplitCommandTokens(command);
  out << indent << "command: [";
  for (std::size_t index = 0; index < tokens.size(); ++index) {
    if (index > 0) {
      out << ", ";
    }
    out << "\"" << EscapeYamlDoubleQuoted(tokens[index]) << "\"";
  }
  out << "]\n";
}

std::string ResolveLoggingValue(
  const std::map<std::string, std::string>& overrides,
  const char* name,
  const std::string& fallback) {
  if (const auto value = overrides.find(name); value != overrides.end()) {
    return value->second;
  }
  return fallback;
}

}  // namespace

ContainerLoggingConfig ResolveContainerLoggingConfig(
  const ContainerLoggingConfig& defaults,
  const std::map<std::string, std::string>& overrides) {
  ContainerLoggingConfig config{.driver = {}, .max_size = {}, .max_file = {}, .compress = {}};
  config.driver = ResolveLoggingValue(overrides, "NAIM_CONTAINER_LOG_DRIVER", defaults.driver);
  const bool supports_file_rotation = config.driver == "local" || config.driver == "json-file";
  if (supports_file_rotation) {
    config.max_size =
        ResolveLoggingValue(overrides, "NAIM_CONTAINER_LOG_MAX_SIZE", defaults.max_size);
    config.max_file =
        ResolveLoggingValue(overrides, "NAIM_CONTAINER_LOG_MAX_FILE", defaults.max_file);
    config.compress =
        ResolveLoggingValue(overrides, "NAIM_CONTAINER_LOG_COMPRESS", defaults.compress);
  }
  return config;
}

std::string RenderContainerLoggingYaml(
  const ContainerLoggingConfig& config,
  const std::string& indent) {
  if (config.driver.empty() || config.driver == "inherit") {
    return {};
  }
  std::ostringstream out;
  out << indent << "logging:\n";
  out << indent << "  driver: \"" << EscapeYamlDoubleQuoted(config.driver) << "\"\n";
  const std::vector<std::pair<std::string, std::string>> options{
      {"max-size", config.max_size},
      {"max-file", config.max_file},
      {"compress", config.compress},
  };
  bool rendered_options = false;
  for (const auto& [name, value] : options) {
    if (value.empty()) {
      continue;
    }
    if (!rendered_options) {
      out << indent << "  options:\n";
      rendered_options = true;
    }
    out << indent << "    " << name << ": \"" << EscapeYamlDoubleQuoted(value)
        << "\"\n";
  }
  return out.str();
}

std::string RenderComposeYaml(const NodeComposePlan& plan) {
  std::ostringstream out;
  const std::string mesh_network_key = "plane-mesh";
  const std::string mesh_network_name = "naim-" + plan.plane_name + "-mesh";
  const bool has_voice_boundary = std::any_of(plan.services.begin(), plan.services.end(),
      [](const ComposeService& service) {
        return service.voice_maker_component != VoiceMakerComponent::None;
      });

  const bool has_inference_boundary = std::any_of(plan.services.begin(), plan.services.end(),
      [](const ComposeService& service) {
        return service.inference_component != InferenceComponent::None;
      });

  out << "name: naim-" << plan.plane_name << "-" << plan.node_name << "\n";
  out << (plan.services.empty() ? "services: {}\n" : "services:\n");

  for (const auto& service : plan.services) {
    out << "  " << service.name << ":\n";
    out << "    image: " << service.image << "\n";
    RenderCommand(out, "    ", service.command);
    out << "    restart: unless-stopped\n";
    if (service.memory_limit_mb.has_value()) {
      out << "    mem_limit: " << *service.memory_limit_mb << "m\n";
    }
    if (service.memory_swap_limit_mb.has_value()) {
      out << "    memswap_limit: " << *service.memory_swap_limit_mb << "m\n";
    }
    if (service.voice_maker_component != VoiceMakerComponent::None &&
        service.voice_maker_component != VoiceMakerComponent::Gateway &&
        service.voice_maker_component != VoiceMakerComponent::Model)
      throw std::invalid_argument("invalid internal voice component");
    const bool voice_boundary = service.voice_maker_component != VoiceMakerComponent::None;
    if (service.inference_component != InferenceComponent::None &&
        service.inference_component != InferenceComponent::Model &&
        service.inference_component != InferenceComponent::Worker &&
        service.inference_component != InferenceComponent::Interaction &&
        service.inference_component != InferenceComponent::Link)
      throw std::invalid_argument("invalid internal inference component");
    if (service.inference_component == InferenceComponent::Link &&
        (!service.volumes.empty() || service.gpu_device.has_value() ||
         !service.gpu_devices.empty() || service.privileged))
      throw std::invalid_argument("a plane link has no mounts, GPUs or privileges");
    const bool inference_model = service.inference_component == InferenceComponent::Model ||
                                 service.inference_component == InferenceComponent::Worker;
    if (voice_boundary && service.inference_component != InferenceComponent::None)
      throw std::invalid_argument("a service cannot have two model boundary roles");
    const bool isolated_runtime = voice_boundary || inference_model;
    for (const auto& option : service.security_opts) {
      // Only the program sandbox may open the masked /proc paths, and no
      // service may turn its seccomp or AppArmor profile off.
      if (option.find("unconfined") != std::string::npos &&
          !(service.program_sandbox && option == "systempaths=unconfined"))
        throw std::invalid_argument("a service cannot disable its security profile");
    }
    if (service.program_sandbox && (isolated_runtime || service.privileged))
      throw std::invalid_argument("the program sandbox cannot be a model boundary");
    if (inference_model) {
      for (const auto& port : service.published_ports) {
        if (port.host_ip != "127.0.0.1" && port.host_ip != "::1")
          throw std::invalid_argument("Remote model RPC requires an operator-admitted private relay");
      }
    }
    if (isolated_runtime) {
      if (service.privileged) throw std::invalid_argument("isolated voice cannot run privileged");
      for (const auto& volume : service.volumes) {
        // Alias and actual filesystem admission is performed on the host before startup.
        if (IsForbiddenVoiceMount(volume.source))
          throw PlaneRequestRefused("a model or voice service cannot use the host folder '" +
                                    volume.source + "'");
      }
      out << "    user: \"" << (inference_model ? "10004:10004" :
          service.voice_maker_component == VoiceMakerComponent::Model ? "10003:10003" : "10002:10002") << "\"\n";
      if (!service.device_group_ids.empty()) {
        out << "    group_add:\n";
        for (const auto group : service.device_group_ids) {
          if (group == 0 || group == 10002 || group == 10003 || group == 10004)
            throw std::invalid_argument("model device groups cannot grant service authority");
          out << "      - \"" << group << "\"\n";
        }
      }
      out << "    read_only: true\n";
      out << "    tmpfs: [\"/tmp:rw,nosuid,nodev\"]\n";
      out << "    cap_drop: [ALL]\n";
      out << "    dns: [127.0.0.1]\n";
      out << "    security_opt:\n      - no-new-privileges:true\n";
      for (const auto& option : service.security_opts) {
        if (option != "no-new-privileges:true") out << "      - " << option << "\n";
      }
    }
    out << RenderContainerLoggingYaml(
      ResolveContainerLoggingConfig(plan.logging, service.environment), "    ");

    if (!service.depends_on.empty()) {
      out << "    depends_on:\n";
      for (const auto& dependency : service.depends_on) {
        out << "      - " << dependency << "\n";
      }
    }

    if (!service.environment.empty()) {
      out << "    environment:\n";
      for (const auto& entry : service.environment) {
        if (!IsValidEnvName(entry.first))
          throw PlaneRequestRefused("invalid Compose environment variable name");
      }
      RenderKeyValueMap(out, "      ", service.environment);
    }

    if (!service.labels.empty()) {
      out << "    labels:\n";
      RenderKeyValueMap(out, "      ", service.labels);
    }

    if (!isolated_runtime && !service.security_opts.empty()) {
      out << "    security_opt:\n";
      for (const auto& security_opt : service.security_opts) {
        out << "      - " << security_opt << "\n";
      }
    }
    if (!isolated_runtime) {
      if (service.user.has_value()) {
        out << "    user: \"" << EscapeYamlDoubleQuoted(*service.user) << "\"\n";
      }
      if (service.read_only_root) {
        out << "    read_only: true\n";
      }
      if (!service.tmpfs.empty()) {
        out << "    tmpfs:\n";
        for (const auto& mount : service.tmpfs) {
          out << "      - \"" << EscapeYamlDoubleQuoted(mount) << "\"\n";
        }
      }
      if (!service.cap_drop.empty()) {
        out << "    cap_drop:\n";
        for (const auto& capability : service.cap_drop) {
          out << "      - " << capability << "\n";
        }
      }
    }

    if (service.privileged) {
      out << "    privileged: true\n";
    }

    if (!service.extra_hosts.empty()) {
      out << "    extra_hosts:\n";
      for (const auto& extra_host : service.extra_hosts) {
        out << "      - \"" << extra_host << "\"\n";
      }
    }

    // Logic for GPU detection
    std::vector<std::string> gpu_devices = UniqueGpuDevices(service.gpu_devices);
    if (gpu_devices.empty() && service.gpu_device.has_value()) {
      gpu_devices.push_back(*service.gpu_device);
    }

    const bool is_amd = service.gpu_backend == "rocm";
    const bool vulkan_drm =
        service.gpu_backend == "vulkan" && !gpu_devices.empty() &&
        std::all_of(gpu_devices.begin(), gpu_devices.end(),
                    [](const auto& device) {
                      return std::regex_match(device, kDrmRenderNode);
                    });
    if (service.gpu_backend == "vulkan" && !gpu_devices.empty() &&
        !vulkan_drm) {
      for (const auto& device : gpu_devices)
        if (!std::regex_match(device, kNvidiaDevice))
          throw PlaneRequestRefused(
              "Use explicit DRM render nodes or NVIDIA device selectors for "
              "Vulkan.");
    }
    if (service.use_nvidia_runtime && !is_amd && !vulkan_drm)
      out << "    runtime: nvidia\n";

    if (service.shm_size.has_value() && !service.shm_size->empty()) {
      out << "    shm_size: " << *service.shm_size << "\n";
    }

    if (!service.volumes.empty()) {
      out << "    volumes:\n";
      for (const auto& volume : service.volumes) {
        out << "      - type: bind\n";
        out << "        source: " << BindPath(volume.source) << "\n";
        out << "        target: " << BindPath(volume.target) << "\n";
        if (volume.read_only) {
          out << "        read_only: true\n";
        }
      }
    }

    if (!service.published_ports.empty()) {
      out << "    ports:\n";
      for (const auto& port : service.published_ports) {
        if (!IsPublishAddress(port.host_ip))
          throw PlaneRequestRefused("invalid Compose publish address");
        const auto host = port.host_ip.contains(':') ? "[" + port.host_ip + "]" : port.host_ip;
        out << "      - \"" << host << ":" << port.host_port << ":"
            << port.container_port << "\"\n";
      }
    }

    out << "    networks:\n";
    if (voice_boundary) out << "      voice-model: {}\n";
    if (service.inference_component != InferenceComponent::None)
      out << "      inference-model: {}\n";
    if (service.voice_maker_component != VoiceMakerComponent::Model && !inference_model) {
      out << "      " << mesh_network_key << ":\n";
      out << "        aliases:\n";
      out << "          - " << service.name << "\n";
      for (const auto& alias : service.network_aliases) {
        if (!alias.empty() && alias != service.name) out << "          - " << alias << "\n";
      }
    }

    // Render GPU specific blocks
    if (!gpu_devices.empty()) {
      if (vulkan_drm) {
        out << "    devices:\n";
        for (const auto& device : gpu_devices)
          out << "      - " << device << ":" << device << "\n";
      } else if (is_amd) {
        // AMD ROCm path
        out << "    devices:\n";
        out << "      - /dev/kfd:/dev/kfd\n";
        out << "      - /dev/dri:/dev/dri\n";
        if (!isolated_runtime) out << "    privileged: true\n";
      } else if (service.gpu_backend != "cpu") {
        // NVIDIA CUDA or Vulkan with the NVIDIA container toolkit
        std::ostringstream device_ids;
        for (std::size_t index = 0; index < gpu_devices.size(); ++index) {
          if (index > 0) {
            device_ids << ", ";
          }
          device_ids << "\"" << gpu_devices[index] << "\"";
        }
        out << "    gpus:\n";
        out << "      - driver: nvidia\n";
        out << "        device_ids: [" << device_ids.str() << "]\n";
        out << "    deploy:\n";
        out << "      resources:\n";
        out << "        reservations:\n";
        out << "          devices:\n";
        out << "            - driver: nvidia\n";
        out << "              device_ids: [" << device_ids.str() << "]\n";
        out << "              capabilities: [gpu]\n";
      }
    }

    out << "    healthcheck:\n";
    RenderHealthcheckTest(out, "      ", service.healthcheck);
    RenderHealthcheckTiming(out, "      ", service);
  }

  out << "networks:\n";
  out << "  " << mesh_network_key << ":\n";
  out << "    external: true\n";
  out << "    name: " << mesh_network_name << "\n";
  if (has_voice_boundary) {
    out << "  voice-model:\n    external: true\n";
    out << "    name: naim-" << plan.plane_name << "-voice-model-private-mesh-v1\n";
  }

  if (has_inference_boundary) {
    out << "  inference-model:\n    external: true\n";
    out << "    name: naim-" << plan.plane_name << "-inference-model-private-mesh-v1\n";
  }

  return out.str();
}

}  // namespace naim
