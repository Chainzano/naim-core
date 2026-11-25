#include "naim/state/desired_state_sqlite_codec.h"

#include <nlohmann/json.hpp>
#include <stdexcept>
#include <utility>

#include "naim/state/state_json_settings_codecs.h"
#include "naim/state/state_json_runtime_codecs.h"

namespace naim {

namespace {

using nlohmann::json;

}  // namespace

std::string DesiredStateSqliteCodec::SerializeInferenceSettings(
    const InferenceRuntimeSettings& settings) {
  return json{
      {"primary_infer_node", settings.primary_infer_node},
      {"runtime_engine", settings.runtime_engine},
      {"data_parallel_mode", settings.data_parallel_mode},
      {"data_parallel_lb_mode", settings.data_parallel_lb_mode},
      {"api_server_count", settings.api_server_count},
      {"worker_group_id", settings.worker_group_id},
      {"distributed_backend", settings.distributed_backend},
      {"worker_selection_policy", settings.worker_selection_policy},
      {"net_if", settings.net_if},
      {"models_root", settings.models_root},
      {"model_cache_dir", settings.model_cache_dir},
      {"runtime_log_dir", settings.runtime_log_dir},
      {"api_port", settings.api_port},
      {"max_model_len", settings.max_model_len},
      {"tensor_parallel_size", settings.tensor_parallel_size},
      {"pipeline_parallel_size", settings.pipeline_parallel_size},
      {"enable_expert_parallel", settings.enable_expert_parallel},
      {"max_num_seqs", settings.max_num_seqs},
      {"max_num_batched_tokens", settings.max_num_batched_tokens},
      {"gpu_memory_utilization", settings.gpu_memory_utilization},
      {"enforce_eager", settings.enforce_eager},
      {"dtype", settings.dtype},
      {"quantization", settings.quantization},
      {"quantization_config", settings.quantization_config},
      {"kv_cache_dtype", settings.kv_cache_dtype},
      {"calculate_kv_scales", settings.calculate_kv_scales},
      {"enable_prefix_caching", settings.enable_prefix_caching},
      {"prefix_match_unit", settings.prefix_match_unit},
      {"speculative_config_json", settings.speculative_config_json},
      {"compilation_config_json", settings.compilation_config_json},
      {"tokenizer_mode", settings.tokenizer_mode},
      {"reasoning_parser", settings.reasoning_parser},
      {"reasoning_end_text", settings.reasoning_end_text},
      {"tool_call_parser", settings.tool_call_parser},
      {"enable_auto_tool_choice", settings.enable_auto_tool_choice},
      {"language_model_only", settings.language_model_only},
      {"vllm_fp8_scale_artifact", settings.vllm_fp8_scale_artifact},
      {"vllm_fp8_scale_policy", settings.vllm_fp8_scale_policy},
      {"vllm_tuned_config_folder", settings.vllm_tuned_config_folder},
      {"moe_backend", settings.moe_backend},
      {"attention_backend", settings.attention_backend},
      {"gdn_prefill_backend", settings.gdn_prefill_backend},
      {"flashinfer_sampler", settings.flashinfer_sampler},
      {"flashinfer_autotune", settings.flashinfer_autotune},
      {"trust_remote_code", settings.trust_remote_code},
      {"gguf_cache_dir", settings.gguf_cache_dir},
      {"infer_log_dir", settings.infer_log_dir},
      {"llama_port", settings.llama_port},
      {"llama_ctx_size", settings.llama_ctx_size},
      {"llama_threads", settings.llama_threads},
      {"llama_gpu_layers", settings.llama_gpu_layers},
      {"inference_healthcheck_retries", settings.inference_healthcheck_retries},
      {"inference_healthcheck_interval_sec", settings.inference_healthcheck_interval_sec},
      {"rendezvous_port", settings.rendezvous_port},
  }
      .dump();
}

std::string DesiredStateSqliteCodec::SerializeBootstrapModelSpec(
    const std::optional<BootstrapModelSpec>& bootstrap_model) {
  if (!bootstrap_model.has_value()) {
    return "";
  }
  json value = {
      {"model_id", bootstrap_model->model_id},
      {"materialization_mode", bootstrap_model->materialization_mode},
  };
  if (bootstrap_model->served_model_name.has_value()) {
    value["served_model_name"] = *bootstrap_model->served_model_name;
  }
  if (bootstrap_model->local_path.has_value()) {
    value["local_path"] = *bootstrap_model->local_path;
  }
  if (bootstrap_model->source_node_name.has_value()) {
    value["source_node_name"] = *bootstrap_model->source_node_name;
  }
  if (!bootstrap_model->source_paths.empty()) {
    value["source_paths"] = bootstrap_model->source_paths;
  }
  if (bootstrap_model->source_url.has_value()) {
    value["source_url"] = *bootstrap_model->source_url;
  }
  if (!bootstrap_model->source_urls.empty()) {
    value["source_urls"] = bootstrap_model->source_urls;
  }
  if (bootstrap_model->target_filename.has_value()) {
    value["target_filename"] = *bootstrap_model->target_filename;
  }
  if (bootstrap_model->sha256.has_value()) {
    value["sha256"] = *bootstrap_model->sha256;
  }
  return value.dump();
}

std::optional<BootstrapModelSpec> DesiredStateSqliteCodec::DeserializeBootstrapModelSpec(
    const std::string& json_text) {
  if (json_text.empty()) {
    return std::nullopt;
  }
  const json value = json::parse(json_text);
  if (!value.is_object()) {
    return std::nullopt;
  }
  BootstrapModelSpec bootstrap_model;
  bootstrap_model.model_id = value.value("model_id", std::string{});
  bootstrap_model.materialization_mode =
      value.value("materialization_mode", bootstrap_model.materialization_mode);
  if (value.contains("served_model_name") && !value.at("served_model_name").is_null()) {
    bootstrap_model.served_model_name = value.at("served_model_name").get<std::string>();
  }
  if (value.contains("local_path") && !value.at("local_path").is_null()) {
    bootstrap_model.local_path = value.at("local_path").get<std::string>();
  }
  if (value.contains("source_node_name") && !value.at("source_node_name").is_null()) {
    bootstrap_model.source_node_name = value.at("source_node_name").get<std::string>();
  }
  if (value.contains("source_paths") && value.at("source_paths").is_array()) {
    bootstrap_model.source_paths = value.at("source_paths").get<std::vector<std::string>>();
  }
  if (value.contains("source_url") && !value.at("source_url").is_null()) {
    bootstrap_model.source_url = value.at("source_url").get<std::string>();
  }
  if (value.contains("source_urls") && value.at("source_urls").is_array()) {
    bootstrap_model.source_urls = value.at("source_urls").get<std::vector<std::string>>();
  }
  if (value.contains("target_filename") && !value.at("target_filename").is_null()) {
    bootstrap_model.target_filename = value.at("target_filename").get<std::string>();
  }
  if (value.contains("sha256") && !value.at("sha256").is_null()) {
    bootstrap_model.sha256 = value.at("sha256").get<std::string>();
  }
  return bootstrap_model;
}

std::optional<InteractionSettings> DesiredStateSqliteCodec::DeserializeInteractionSettings(
    const std::string& json_text) {
  if (json_text.empty()) {
    return std::nullopt;
  }
  const json value = json::parse(json_text);
  if (!value.is_object()) {
    return std::nullopt;
  }
  return StateJsonSettingsCodecs::InteractionSettingsFromJson(value);
}

InferenceRuntimeSettings DesiredStateSqliteCodec::DeserializeInferenceSettings(
    const std::string& json_text) {
  InferenceRuntimeSettings settings;
  if (json_text.empty()) {
    return settings;
  }

  const json value = json::parse(json_text);
  settings.primary_infer_node =
      value.value("primary_infer_node", settings.primary_infer_node);
  settings.runtime_engine = value.value("runtime_engine", settings.runtime_engine);
  settings.data_parallel_mode =
      value.value("data_parallel_mode", settings.data_parallel_mode);
  settings.data_parallel_lb_mode =
      value.value("data_parallel_lb_mode", settings.data_parallel_lb_mode);
  settings.api_server_count =
      value.value("api_server_count", settings.api_server_count);
  settings.worker_group_id = value.value("worker_group_id", settings.worker_group_id);
  settings.distributed_backend =
      value.value("distributed_backend", settings.distributed_backend);
  settings.worker_selection_policy =
      value.value("worker_selection_policy", settings.worker_selection_policy);
  settings.net_if = value.value("net_if", settings.net_if);
  settings.models_root = value.value("models_root", settings.models_root);
  settings.model_cache_dir = value.value("model_cache_dir", settings.model_cache_dir);
  settings.runtime_log_dir = value.value("runtime_log_dir", settings.runtime_log_dir);
  settings.api_port = value.value("api_port", value.value("llama_port", settings.api_port));
  settings.max_model_len =
      value.value("max_model_len", value.value("llama_ctx_size", settings.max_model_len));
  settings.tensor_parallel_size =
      value.value("tensor_parallel_size", settings.tensor_parallel_size);
  settings.pipeline_parallel_size =
      value.value("pipeline_parallel_size", settings.pipeline_parallel_size);
  settings.enable_expert_parallel =
      value.value("enable_expert_parallel", settings.enable_expert_parallel);
  settings.max_num_seqs = value.value("max_num_seqs", settings.max_num_seqs);
  settings.max_num_batched_tokens =
      value.value("max_num_batched_tokens", settings.max_num_batched_tokens);
  settings.gpu_memory_utilization =
      value.value("gpu_memory_utilization", settings.gpu_memory_utilization);
  settings.enforce_eager = value.value("enforce_eager", settings.enforce_eager);
  settings.dtype = value.value("dtype", settings.dtype);
  settings.quantization = value.value("quantization", settings.quantization);
  settings.quantization_config =
      value.value("quantization_config", settings.quantization_config);
  settings.kv_cache_dtype = value.value("kv_cache_dtype", settings.kv_cache_dtype);
  settings.calculate_kv_scales =
      value.value("calculate_kv_scales", settings.calculate_kv_scales);
  settings.enable_prefix_caching =
      value.value("enable_prefix_caching", settings.enable_prefix_caching);
  settings.prefix_match_unit =
      value.value("prefix_match_unit", settings.prefix_match_unit);
  settings.speculative_config_json =
      value.value("speculative_config_json", settings.speculative_config_json);
  settings.compilation_config_json =
      value.value("compilation_config_json", settings.compilation_config_json);
  settings.tokenizer_mode = value.value("tokenizer_mode", settings.tokenizer_mode);
  settings.reasoning_parser = value.value("reasoning_parser", settings.reasoning_parser);
  settings.reasoning_end_text =
      value.value("reasoning_end_text", settings.reasoning_end_text);
  settings.tool_call_parser = value.value("tool_call_parser", settings.tool_call_parser);
  settings.enable_auto_tool_choice =
      value.value("enable_auto_tool_choice", settings.enable_auto_tool_choice);
  settings.language_model_only =
      value.value("language_model_only", settings.language_model_only);
  settings.vllm_fp8_scale_artifact =
      value.value("vllm_fp8_scale_artifact", settings.vllm_fp8_scale_artifact);
  settings.vllm_fp8_scale_policy =
      value.value("vllm_fp8_scale_policy", settings.vllm_fp8_scale_policy);
  if (settings.vllm_fp8_scale_policy.empty()) {
    settings.vllm_fp8_scale_policy = "disabled";
  }
  settings.vllm_tuned_config_folder =
      value.value("vllm_tuned_config_folder", settings.vllm_tuned_config_folder);
  settings.moe_backend = value.value("moe_backend", settings.moe_backend);
  settings.attention_backend = value.value("attention_backend", settings.attention_backend);
  settings.gdn_prefill_backend = value.value("gdn_prefill_backend", settings.gdn_prefill_backend);
  settings.flashinfer_sampler = value.value("flashinfer_sampler", settings.flashinfer_sampler);
  settings.flashinfer_autotune = value.value("flashinfer_autotune", settings.flashinfer_autotune);
  settings.trust_remote_code =
      value.value("trust_remote_code", settings.trust_remote_code);
  settings.reasoning_parser =
      value.value("reasoning_parser", settings.reasoning_parser);
  settings.tool_call_parser =
      value.value("tool_call_parser", settings.tool_call_parser);
  settings.enable_auto_tool_choice =
      value.value("enable_auto_tool_choice", settings.enable_auto_tool_choice);
  settings.language_model_only =
      value.value("language_model_only", settings.language_model_only);
  settings.gguf_cache_dir =
      value.value("gguf_cache_dir", value.value("model_cache_dir", settings.gguf_cache_dir));
  settings.infer_log_dir =
      value.value("infer_log_dir", value.value("runtime_log_dir", settings.infer_log_dir));
  settings.llama_port = value.value("llama_port", value.value("api_port", settings.llama_port));
  settings.llama_ctx_size =
      value.value("llama_ctx_size", value.value("max_model_len", settings.llama_ctx_size));
  settings.llama_threads = value.value("llama_threads", settings.llama_threads);
  settings.llama_gpu_layers = value.value("llama_gpu_layers", settings.llama_gpu_layers);
  settings.inference_healthcheck_retries = value.value(
      "inference_healthcheck_retries", settings.inference_healthcheck_retries);
  settings.inference_healthcheck_interval_sec = value.value(
      "inference_healthcheck_interval_sec", settings.inference_healthcheck_interval_sec);
  settings.rendezvous_port = value.value("rendezvous_port", settings.rendezvous_port);
  if (settings.model_cache_dir.empty()) {
    settings.model_cache_dir = settings.gguf_cache_dir;
  }
  if (settings.gguf_cache_dir.empty()) {
    settings.gguf_cache_dir = settings.model_cache_dir;
  }
  if (settings.runtime_log_dir.empty()) {
    settings.runtime_log_dir = settings.infer_log_dir;
  }
  if (settings.infer_log_dir.empty()) {
    settings.infer_log_dir = settings.runtime_log_dir;
  }
  if (settings.api_port <= 0) {
    settings.api_port = settings.llama_port;
  }
  if (settings.llama_port <= 0) {
    settings.llama_port = settings.api_port;
  }
  if (settings.max_model_len <= 0) {
    settings.max_model_len = settings.llama_ctx_size;
  }
  if (settings.llama_ctx_size <= 0) {
    settings.llama_ctx_size = settings.max_model_len;
  }
  return settings;
}

std::string DesiredStateSqliteCodec::SerializeGatewaySettings(const GatewaySettings& settings) {
  return json{
      {"listen_host", settings.listen_host},
      {"listen_port", settings.listen_port},
      {"server_name", settings.server_name},
  }
      .dump();
}

std::string DesiredStateSqliteCodec::SerializeRuntimeGpuNodes(
    const std::vector<RuntimeGpuNode>& gpu_nodes) {
  json value = json::array();
  for (const auto& gpu_node : gpu_nodes) {
    value.push_back(StateJsonRuntimeCodecs::ToJson(gpu_node));
  }
  return value.dump();
}

std::vector<RuntimeGpuNode> DesiredStateSqliteCodec::DeserializeRuntimeGpuNodes(
    const std::string& json_text) {
  std::vector<RuntimeGpuNode> gpu_nodes;
  if (json_text.empty()) {
    return gpu_nodes;
  }

  const json value = json::parse(json_text);
  for (const auto& item : value) {
    gpu_nodes.push_back(
        RuntimeGpuNode{
            item.value("name", std::string{}),
            item.value("node_name", std::string{}),
            item.value("gpu_device", std::string{}),
            ParsePlacementMode(item.value("placement_mode", std::string("manual"))),
            ParseGpuShareMode(item.value("share_mode", std::string("exclusive"))),
            item.value("gpu_fraction", 0.0),
            item.value("priority", 100),
            item.value("preemptible", false),
            item.contains("memory_cap_mb") && !item.at("memory_cap_mb").is_null()
                ? std::optional<int>(item.at("memory_cap_mb").get<int>())
                : std::nullopt,
            item.value("enabled", true),
        });
  }
  return gpu_nodes;
}

GatewaySettings DesiredStateSqliteCodec::DeserializeGatewaySettings(const std::string& json_text) {
  GatewaySettings settings;
  if (json_text.empty()) {
    return settings;
  }

  const json value = json::parse(json_text);
  settings.listen_host = value.value("listen_host", settings.listen_host);
  settings.listen_port = value.value("listen_port", settings.listen_port);
  settings.server_name = value.value("server_name", settings.server_name);
  return settings;
}

DiskKind DesiredStateSqliteCodec::ParseDiskKind(const std::string& value) {
  return StateJsonRuntimeCodecs::ParseDiskKind(value);
}

InstanceRole DesiredStateSqliteCodec::ParseInstanceRole(const std::string& value) {
  return StateJsonRuntimeCodecs::ParseInstanceRole(value);
}

}  // namespace naim
