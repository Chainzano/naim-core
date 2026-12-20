#include "naim/api/settings/control_node_settings_loader.h"

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <utility>

#include "naim/http/http_request_reader.h"
#include "naim/settings/shared_settings_loader.h"

namespace naim::controller {

ControlNodeSettingsLoader::ControlNodeSettingsLoader(Environment environment)
    : environment_(std::move(environment)) {}

ControlNodeSettings ControlNodeSettingsLoader::Load() const {
  const auto& env = environment_;
  const SharedSettingsLoader shared(env);
  ControlNodeSettings settings;
  auto& control = settings.control;
  control.node_names = {.controller = env.Text("NAIM_CONTROLLER_NODE_NAME"),
                        .node_agent = env.Text("NAIM_HOSTD_NODE_NAME"),
                        .host = env.Text("HOSTNAME")};
  control.upstreams = {.admin = env.Text("NAIM_CONTROLLER_ADMIN_UPSTREAM"),
                       .internal = env.Text("NAIM_CONTROLLER_INTERNAL_UPSTREAM"),
                       .skills_factory = env.Text("NAIM_SKILLS_FACTORY_UPSTREAM")};
  control.direct_runtime.routes = env.Text("NAIM_CONTROLLER_DIRECT_RUNTIME_ROUTES");
  control.links = Links();
  control.knowledge = {.token_file = shared.KnowledgeTokenFile(),
                       .image = env.Text("NAIM_KNOWLEDGE_IMAGE", control.knowledge.image)};
  control.hugging_face = shared.HuggingFace();
  control.models = ModelTools();
  control.compose = shared.Compose();
  control.mail.smtp_file = env.Text("NAIM_NOTIFICATION_SMTP_FILE");
  control.retention = Retention();
  control.skills = Skills();
  control.training.storage_automation_preview =
      env.Text("NAIM_TRAINING_STORAGE_AUTOMATION") == "preview";
  settings.sign_in = SignIn();
  settings.mcp = {
      .allowed_hosts = env.Text("NAIM_MCP_ALLOWED_HOSTS"),
      .allowed_origins = env.Text("NAIM_MCP_ALLOWED_ORIGINS"),
      .skill_archive = env.Text("NAIM_MCP_SKILL_ARCHIVE", settings.mcp.skill_archive)};
  settings.managed_operations = {.url = env.Text("NAIM_MANAGED_OPERATIONS_URL"),
                                 .token_file = env.Text("NAIM_MANAGED_OPERATIONS_TOKEN_FILE")};
  return settings;
}

PublicLinks ControlNodeSettingsLoader::Links() const {
  return {.url = environment_.Text("NAIM_PUBLIC_URL"),
          .invite_path = environment_.Text("NAIM_INVITE_PATH"),
          .login_path = environment_.Text("NAIM_LOGIN_LINK_PATH"),
          .training_run_path = environment_.Text("NAIM_TRAINING_RUN_PATH")};
}

SignInSettings ControlNodeSettingsLoader::SignIn() const {
  const SignInSettings defaults;
  const auto trust = environment_.Text("NAIM_TRUST_PROXY_HEADERS");
  return {.rp_id = environment_.Text("NAIM_WEBAUTHN_RP_ID"),
          .rp_name = environment_.Text("NAIM_WEBAUTHN_RP_NAME", defaults.rp_name),
          .origin = environment_.Text("NAIM_WEBAUTHN_ORIGIN"),
          .base_path = environment_.Text("NAIM_PUBLIC_BASE_PATH", defaults.base_path),
          .trust_proxy_headers = trust == "1" || HttpRequestReader::Lowercase(trust) == "true"};
}

ModelToolSettings ControlNodeSettingsLoader::ModelTools() const {
  // The second name is the one of the llama.cpp images.
  const auto tool = [this](const char* name, const char* image_name) {
    return environment_.Text(name, environment_.Text(image_name));
  };
  ModelToolSettings tools;
  tools.python = tool("NAIM_MODEL_LIBRARY_PYTHON", "NAIM_LLAMA_CPP_PYTHON");
  tools.convert_script = tool("NAIM_MODEL_LIBRARY_CONVERT_SCRIPT", "NAIM_LLAMA_CPP_CONVERT_SCRIPT");
  tools.quantize = tool("NAIM_MODEL_LIBRARY_QUANTIZE_BIN", "NAIM_LLAMA_CPP_QUANTIZE");
  tools.vllm_fp8_calibrator =
      tool("NAIM_MODEL_LIBRARY_VLLM_FP8_CALIBRATOR", "NAIM_VLLM_FP8_SCALE_CALIBRATOR");
  const auto roots = environment_.Text("NAIM_NODE_MODEL_LIBRARY_ROOTS");
  for (std::size_t begin = 0; begin < roots.size();) {
    const auto end = std::min(roots.find_first_of(":;", begin), roots.size());
    if (end > begin) {
      tools.library_roots.push_back(roots.substr(begin, end - begin));
    }
    begin = end + 1;
  }
  return tools;
}

template <typename Number>
void ControlNodeSettingsLoader::ReadNumber(const char* name, Number& setting) const {
  const auto text = environment_.Text(name);
  if (text.empty()) {
    return;
  }
  try {
    setting = static_cast<Number>(std::stoull(text));
  } catch (const std::exception&) {
    throw std::invalid_argument(std::string(name) + " must be a whole number");
  }
}

TelemetrySettings ControlNodeSettingsLoader::Telemetry() const {
  TelemetrySettings settings;
  auto& [retention, thresholds] = settings;
  ReadNumber("NAIM_TELEMETRY_HOT_HISTORY_CAPACITY", retention.hot_history_capacity);
  ReadNumber("NAIM_TELEMETRY_STREAM_BATCH_LIMIT", retention.stream_batch_limit);
  ReadNumber("NAIM_TELEMETRY_DURABLE_HISTORY_CAPACITY", retention.durable_history_capacity);
  ReadNumber("NAIM_TELEMETRY_WARM_BUCKET_MS", retention.warm_bucket_ms);
  ReadNumber("NAIM_TELEMETRY_COLD_BUCKET_MS", retention.cold_bucket_ms);
  ReadNumber("NAIM_TELEMETRY_STALE_WARNING_MS", thresholds.stale_warning_ms);
  ReadNumber("NAIM_TELEMETRY_STALE_CRITICAL_MS", thresholds.stale_critical_ms);
  ReadNumber("NAIM_TELEMETRY_INGEST_WARNING_MS", thresholds.ingest_warning_ms);
  ReadNumber("NAIM_TELEMETRY_QUEUE_WARNING_MS", thresholds.queue_warning_ms);
  ReadNumber("NAIM_TELEMETRY_BROWSER_APPLY_WARNING_MS", thresholds.browser_apply_warning_ms);
  return settings;
}

RetentionSettings ControlNodeSettingsLoader::Retention() const {
  // A wrong number has no effect.
  const auto rows = [this](const char* name, const std::int64_t fallback) {
    try {
      return static_cast<std::int64_t>(
          std::stoll(environment_.Text(name, std::to_string(fallback))));
    } catch (const std::exception&) {
      return fallback;
    }
  };
  const RetentionSettings defaults;
  const auto proxy_assignments =
      rows("NAIM_PROXY_ASSIGNMENT_RETENTION_CAPACITY", defaults.proxy_assignments);
  return {.proxy_assignments = std::in_range<int>(proxy_assignments) ? proxy_assignments
                                                                     : defaults.proxy_assignments,
          .events = rows("NAIM_EVENT_LOG_RETENTION_CAPACITY", defaults.events)};
}

SkillSettings ControlNodeSettingsLoader::Skills() const {
  return {.runner_url = environment_.Text("NAIM_SKILL_RUNNER_URL"),
          .runner_token = environment_.Text("NAIM_SKILL_RUNNER_TOKEN"),
          .authoring_workers = std::clamp(
              std::atoi(environment_.Text("NAIM_SKILL_AUTHORING_WORKERS", "1").c_str()), 0, 8)};
}

}  // namespace naim::controller
