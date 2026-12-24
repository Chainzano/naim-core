#include "naim/state/state_json.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/state/desired_state_v2_projector.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/skill_record_codec.h"
#include "naim/state/state_json_document.h"
#include "naim/state/state_json_runtime_codecs.h"
#include "naim/state/state_json_settings_codecs.h"
#include "naim/state/worker_group_topology.h"

namespace naim {

namespace {

using nlohmann::json;
using RuntimeCodecs = StateJsonRuntimeCodecs;
using SettingsCodecs = StateJsonSettingsCodecs;

bool IsDesiredStateV2(const json& value) {
  return value.is_object() && value.value("version", 0) == 2;
}

void NormalizeInferenceSettings(InferenceRuntimeSettings* settings) {
  if (settings == nullptr) {
    return;
  }
  if (settings->worker_group_id.empty()) {
    settings->worker_group_id = "default-worker-group";
  }
  if (settings->runtime_engine == "llama.cpp") {
    // llama.cpp planes are replicas; stored states can carry the old llama_rpc or local.
    settings->distributed_backend.clear();
  } else if (settings->distributed_backend.empty()) {
    settings->distributed_backend = "mp";
  }
  if (settings->data_parallel_mode.empty()) {
    settings->data_parallel_mode = kDataParallelModeOff;
  }
  if (settings->data_parallel_lb_mode.empty()) {
    settings->data_parallel_lb_mode = kDataParallelLbModeExternal;
  }
  if (settings->worker_selection_policy.empty()) {
    settings->worker_selection_policy = "prefer-free-then-share";
  }
  if (settings->model_cache_dir.empty()) {
    settings->model_cache_dir = settings->gguf_cache_dir;
  }
  if (settings->gguf_cache_dir.empty()) {
    settings->gguf_cache_dir = settings->model_cache_dir;
  }
  if (settings->runtime_log_dir.empty()) {
    settings->runtime_log_dir = settings->infer_log_dir;
  }
  if (settings->infer_log_dir.empty()) {
    settings->infer_log_dir = settings->runtime_log_dir;
  }
  if (settings->api_port <= 0) {
    settings->api_port = settings->llama_port;
  }
  if (settings->llama_port <= 0) {
    settings->llama_port = settings->api_port;
  }
  if (settings->max_model_len <= 0) {
    settings->max_model_len = settings->llama_ctx_size;
  }
  if (settings->llama_ctx_size <= 0) {
    settings->llama_ctx_size = settings->max_model_len;
  }
  if (settings->vllm_fp8_scale_policy.empty()) {
    settings->vllm_fp8_scale_policy = "disabled";
  }
}

std::string ResolvePlacementTargetAliasValue(
    const std::optional<std::string>& placement_target) {
  if (!placement_target.has_value() || placement_target->empty()) {
    return "";
  }
  if (*placement_target == "local") {
    return "local-hostd";
  }
  constexpr const char* kNodePrefix = "node:";
  if (placement_target->rfind(kNodePrefix, 0) == 0) {
    const std::string node_name = placement_target->substr(std::strlen(kNodePrefix));
    if (node_name.empty()) {
      throw std::runtime_error("placement_target node alias is empty");
    }
    return node_name;
  }
  throw std::runtime_error(
      "unsupported placement_target '" + *placement_target +
      "' (expected 'local' or 'node:<name>')");
}

std::set<std::string> CollectPlacementReferencedNodes(const DesiredState& state) {
  std::set<std::string> referenced_nodes;
  if (!state.inference.primary_infer_node.empty()) {
    referenced_nodes.insert(state.inference.primary_infer_node);
  }
  for (const auto& member : state.worker_group.members) {
    if (!member.node_name.empty()) {
      referenced_nodes.insert(member.node_name);
    }
  }
  for (const auto& node : state.nodes) {
    if (!node.name.empty()) {
      referenced_nodes.insert(node.name);
    }
  }
  for (const auto& disk : state.disks) {
    if (!disk.node_name.empty()) {
      referenced_nodes.insert(disk.node_name);
    }
  }
  for (const auto& instance : state.instances) {
    if (!instance.node_name.empty()) {
      referenced_nodes.insert(instance.node_name);
    }
  }
  for (const auto& gpu_node : state.runtime_gpu_nodes) {
    if (!gpu_node.node_name.empty()) {
      referenced_nodes.insert(gpu_node.node_name);
    }
  }
  return referenced_nodes;
}

json ToJson(const TurboQuantFeatureSpec& turboquant) {
  json result = {
      {"enabled", turboquant.enabled},
  };
  if (turboquant.cache_type_k.has_value()) {
    result["cache_type_k"] = *turboquant.cache_type_k;
  }
  if (turboquant.cache_type_v.has_value()) {
    result["cache_type_v"] = *turboquant.cache_type_v;
  }
  return result;
}

json ToJson(const ContextCompressionFeatureSpec& context_compression) {
  return {
      {"enabled", context_compression.enabled},
      {"mode", context_compression.mode},
      {"target", context_compression.target},
      {"memory_priority", context_compression.memory_priority},
  };
}

json ToJson(const ToolDisclosureFeatureSpec& tool_disclosure) {
  return {{"enabled", tool_disclosure.enabled},
          {"minimum_schema_bytes", tool_disclosure.minimum_schema_bytes}};
}

json ToJson(const VoiceListenerFeatureSpec& voice_listener) {
  json source = {
      {"type", "library"},
      {"path", voice_listener.model.source_path},
  };
  if (!voice_listener.model.source_node_name.empty()) {
    source["node"] = voice_listener.model.source_node_name;
  }
  if (!voice_listener.model.source_paths.empty() &&
      !(voice_listener.model.source_paths.size() == 1 &&
        voice_listener.model.source_paths.front() == voice_listener.model.source_path)) {
    source["paths"] = voice_listener.model.source_paths;
  }
  json model = {
      {"name", voice_listener.model.name.empty() ? std::string("whisper")
                                                  : voice_listener.model.name},
      {"source", std::move(source)},
      {"mount_path", voice_listener.model.mount_path},
      {"env", voice_listener.model.env_var.empty() ? std::string("WHISPER_MODEL_PATH")
                                                    : voice_listener.model.env_var},
      {"required", voice_listener.model.required},
  };
  json result = {
      {"enabled", voice_listener.enabled},
      {"wake_phrase", voice_listener.wake_phrase},
      {"language", voice_listener.language},
      {"model", std::move(model)},
  };
  if (voice_listener.image.has_value() && !voice_listener.image->empty()) {
    result["image"] = *voice_listener.image;
  }
  return result;
}

json ToJson(const VoiceMakerFeatureSpec& voice_maker) {
  json source = {
      {"type", "library"},
      {"path", voice_maker.model.source_path},
  };
  if (!voice_maker.model.source_node_name.empty()) {
    source["node"] = voice_maker.model.source_node_name;
  }
  if (!voice_maker.model.source_paths.empty() &&
      !(voice_maker.model.source_paths.size() == 1 &&
        voice_maker.model.source_paths.front() == voice_maker.model.source_path)) {
    source["paths"] = voice_maker.model.source_paths;
  }
  json model = {
      {"name", voice_maker.model.name.empty() ? std::string("qwen3-tts") : voice_maker.model.name},
      {"source", std::move(source)},
      {"mount_path", voice_maker.model.mount_path},
      {"env", voice_maker.model.env_var.empty() ? std::string("QWEN3_TTS_MODEL_PATH")
                                                 : voice_maker.model.env_var},
      {"required", voice_maker.model.required},
  };
  json result = {
      {"enabled", voice_maker.enabled},
      {"prewarm", voice_maker.prewarm},
      {"prewarm_profile", voice_maker.prewarm_profile},
      {"engine", voice_maker.engine},
      {"language", voice_maker.language},
      {"voice_profile", voice_maker.voice_profile},
      {"supported_languages", voice_maker.supported_languages},
      {"codec_chunk_frames", voice_maker.codec_chunk_frames},
      {"initial_codec_chunk_frames", voice_maker.initial_codec_chunk_frames},
      {"codec_chunk_ramp", voice_maker.codec_chunk_ramp},
      {"codec_left_context_frames", voice_maker.codec_left_context_frames},
      {"active_stream_window", voice_maker.active_stream_window},
      {"max_num_seqs", voice_maker.max_num_seqs},
      {"stage_kv_cache_memory_mb", voice_maker.stage_kv_cache_memory_mb},
      {"format", voice_maker.output_format},
      {"model", std::move(model)},
  };
  if (voice_maker.image.has_value() && !voice_maker.image->empty()) {
    result["image"] = *voice_maker.image;
  }
  return result;
}

json ToJson(const SecuredConnectionFeatureSpec& secured_connection) {
  return json{
      {"enabled", secured_connection.enabled},
      {"user_ids", secured_connection.user_ids},
  };
}

PlaneRecord PlaneRecordFromJson(const json& value) {
  PlaneRecord plane_record;

  if (!value.is_object()) {
    return plane_record;
  }

  plane_record.name = value.value("name", plane_record.name);
  plane_record.shared_disk_name = value.value("shared_disk_name", plane_record.shared_disk_name);
  plane_record.control_root = value.value("control_root", plane_record.control_root);
  plane_record.artifacts_root = value.value("artifacts_root", plane_record.artifacts_root);
  plane_record.plane_mode = value.value("plane_mode", plane_record.plane_mode);
  plane_record.generation = value.value("generation", plane_record.generation);
  plane_record.applied_generation = value.value("applied_generation", plane_record.applied_generation);
  plane_record.rebalance_iteration = value.value("rebalance_iteration", plane_record.rebalance_iteration);
  plane_record.state = value.value("state", plane_record.state);
  plane_record.created_at = value.value("created_at", plane_record.created_at);

  return plane_record;
}

json ToJson(const PlaneRecord& plane_record) {
  return json{
              {"name", plane_record.name},
              {"shared_disk_name", plane_record.shared_disk_name},
              {"control_root", plane_record.control_root},
              {"artifacts_root", plane_record.artifacts_root},
              {"plane_mode", plane_record.plane_mode},
              {"generation", plane_record.generation},
              {"applied_generation", plane_record.applied_generation},
              {"rebalance_iteration", plane_record.rebalance_iteration},
              {"state", plane_record.state},
              {"created_at", plane_record.created_at},
              };
}

json ToJson(const UserRecord& user_record) {
  return json{
              {"id", user_record.id},
              {"username", user_record.username},
              {"role", user_record.role},
              {"created_at", user_record.created_at},
              {"updated_at", user_record.updated_at},
              {"last_login_at", user_record.last_login_at},
              };
}

UserRecord UserRecordFromJson(const json& value) {
  UserRecord user_record;

  if (!value.is_object()) {
    return user_record;
  }

  user_record.id = value.value("id", user_record.id);
  user_record.username = value.value("username", user_record.username);
  user_record.role = value.value("role", user_record.role);
  user_record.created_at = value.value("created_at", user_record.created_at);
  user_record.updated_at = value.value("updated_at", user_record.updated_at);
  user_record.last_login_at = value.value("last_login_at", user_record.last_login_at);

  return user_record;
}

json DesiredStateToJson(const DesiredState& state) {
  json result = {
      {"plane_name", state.plane_name},
      {"plane_shared_disk_name", state.plane_shared_disk_name},
      {"control_root", state.control_root},
      {"plane_mode", ToString(state.plane_mode)},
      {"district", state.district},
      {"protected",
       state.protected_plane || (state.secured_connection.has_value() &&
                                 state.secured_connection->enabled)},
      {"inference",
       {
           {"primary_infer_node", state.inference.primary_infer_node},
           {"runtime_engine", state.inference.runtime_engine},
           {"gpu_backend", state.inference.gpu_backend},
           {"gpu_backend_by_node", state.inference.gpu_backend_by_node},
           {"infer_backend_images", state.inference.infer_backend_images},
           {"worker_backend_images", state.inference.worker_backend_images},
           {"data_parallel_mode", state.inference.data_parallel_mode},
           {"data_parallel_lb_mode", state.inference.data_parallel_lb_mode},
           {"api_server_count", state.inference.api_server_count},
           {"worker_group_id", state.inference.worker_group_id},
           {"distributed_backend", state.inference.distributed_backend},
           {"worker_selection_policy", state.inference.worker_selection_policy},
           {"net_if", state.inference.net_if},
           {"models_root", state.inference.models_root},
           {"model_cache_dir", state.inference.model_cache_dir},
           {"runtime_log_dir", state.inference.runtime_log_dir},
           {"api_port", state.inference.api_port},
           {"max_model_len", state.inference.max_model_len},
           {"tensor_parallel_size", state.inference.tensor_parallel_size},
           {"pipeline_parallel_size", state.inference.pipeline_parallel_size},
           {"enable_expert_parallel", state.inference.enable_expert_parallel},
           {"max_num_seqs", state.inference.max_num_seqs},
           {"max_num_batched_tokens", state.inference.max_num_batched_tokens},
           {"gpu_memory_utilization", state.inference.gpu_memory_utilization},
           {"kv_cache_memory_bytes", state.inference.kv_cache_memory_bytes},
           {"enforce_eager", state.inference.enforce_eager},
           {"dtype", state.inference.dtype},
           {"tokenizer_mode", state.inference.tokenizer_mode},
           {"quantization", state.inference.quantization},
           {"quantization_config", state.inference.quantization_config},
           {"kv_cache_dtype", state.inference.kv_cache_dtype},
           {"calculate_kv_scales", state.inference.calculate_kv_scales},
           {"enable_prefix_caching", state.inference.enable_prefix_caching},
           {"prefix_match_unit", state.inference.prefix_match_unit},
           {"speculative_config",
            state.inference.speculative_config_json.empty()
                ? nlohmann::json::object()
                : nlohmann::json::parse(
                      state.inference.speculative_config_json)},
           {"compilation_config",
            state.inference.compilation_config_json.empty()
                ? nlohmann::json::object()
                : nlohmann::json::parse(
                      state.inference.compilation_config_json)},
           {"reasoning_parser", state.inference.reasoning_parser},
           {"reasoning_end_text", state.inference.reasoning_end_text},
           {"tool_call_parser", state.inference.tool_call_parser},
           {"enable_auto_tool_choice", state.inference.enable_auto_tool_choice},
           {"language_model_only", state.inference.language_model_only},
           {"vllm_fp8_scale_artifact", state.inference.vllm_fp8_scale_artifact},
           {"vllm_fp8_scale_policy", state.inference.vllm_fp8_scale_policy},
           {"vllm_tuned_config_folder",
            state.inference.vllm_tuned_config_folder},
           {"moe_backend", state.inference.moe_backend},
           {"attention_backend", state.inference.attention_backend},
           {"gdn_prefill_backend", state.inference.gdn_prefill_backend},
           {"flashinfer_sampler", state.inference.flashinfer_sampler},
           {"flashinfer_autotune", state.inference.flashinfer_autotune},
           {"trust_remote_code", state.inference.trust_remote_code},
           {"reasoning_parser", state.inference.reasoning_parser},
           {"reasoning_end_text", state.inference.reasoning_end_text},
           {"tool_call_parser", state.inference.tool_call_parser},
           {"enable_auto_tool_choice", state.inference.enable_auto_tool_choice},
           {"language_model_only", state.inference.language_model_only},
           {"gguf_cache_dir", state.inference.gguf_cache_dir},
           {"infer_log_dir", state.inference.infer_log_dir},
           {"llama_port", state.inference.llama_port},
           {"llama_ctx_size", state.inference.llama_ctx_size},
           {"llama_threads", state.inference.llama_threads},
           {"llama_gpu_layers", state.inference.llama_gpu_layers},
           {"inference_healthcheck_retries",
            state.inference.inference_healthcheck_retries},
           {"inference_healthcheck_interval_sec",
            state.inference.inference_healthcheck_interval_sec},
           {"rendezvous_port", state.inference.rendezvous_port},
       }},
      {"worker_group", RuntimeCodecs::ToJson(state.worker_group)},
      {"gateway",
       {
           {"listen_host", state.gateway.listen_host},
           {"listen_port", state.gateway.listen_port},
           {"server_name", state.gateway.server_name},
       }},
      {"runtime_gpu_nodes", json::array()},
      {"nodes", json::array()},
      {"disks", json::array()},
      {"instances", json::array()},
  };
  if (!state.model_members_json.empty())
    result["models"] = json::parse(state.model_members_json);
  if (!state.office_json.empty())
    result["office"] = json::parse(state.office_json);
  if (!state.parent_plane.empty())
    result["parent_plane"] = state.parent_plane;
  if (state.post_deploy_script.has_value()) {
    result["post_deploy_script"] = *state.post_deploy_script;
  }
  if (state.placement_target.has_value()) {
    result["placement_target"] = *state.placement_target;
  }
  if (state.bootstrap_model.has_value()) {
    result["bootstrap_model"] = SettingsCodecs::ToJson(*state.bootstrap_model);
  }
  if (state.interaction.has_value()) {
    result["interaction"] = SettingsCodecs::ToJson(*state.interaction);
  }
  if (state.skills.has_value()) {
    result["skills"] = SettingsCodecs::ToJson(*state.skills);
  }
  if (state.browsing.has_value()) {
    result["webgateway"] = SettingsCodecs::ToJson(*state.browsing);
  }
  if (state.knowledge.has_value()) {
    result["knowledge"] = SettingsCodecs::ToJson(*state.knowledge);
  }
  if (state.turboquant.has_value() || state.context_compression.has_value() ||
      state.tool_disclosure.has_value() ||
      state.voice_listener.has_value() || state.voice_maker.has_value() ||
      state.secured_connection.has_value()) {
    json features = json::object();
    if (state.turboquant.has_value()) {
      features["turboquant"] = ToJson(*state.turboquant);
    }
    if (state.context_compression.has_value()) {
      features["context_compression"] = ToJson(*state.context_compression);
    }
    if (state.tool_disclosure.has_value()) {
      features["tool_disclosure"] = ToJson(*state.tool_disclosure);
    }
    if (state.voice_listener.has_value()) {
      features["voice_listener"] = ToJson(*state.voice_listener);
    }
    if (state.voice_maker.has_value()) {
      features["voice_maker"] = ToJson(*state.voice_maker);
    }
    if (state.secured_connection.has_value()) {
      features["secured_connection"] = ToJson(*state.secured_connection);
    }
    result["features"] = std::move(features);
  }
  if (state.app_host.has_value()) {
    result["app_host"] = SettingsCodecs::ToJson(*state.app_host);
  }

  for (const auto& gpu_node : state.runtime_gpu_nodes) {
    result["runtime_gpu_nodes"].push_back(RuntimeCodecs::ToJson(gpu_node));
  }
  for (const auto& node : state.nodes) {
    result["nodes"].push_back(RuntimeCodecs::ToJson(node));
  }
  for (const auto& disk : state.disks) {
    result["disks"].push_back(RuntimeCodecs::ToJson(disk));
  }
  for (const auto& instance : state.instances) {
    result["instances"].push_back(RuntimeCodecs::ToJson(instance));
  }
  if (!state.plane_links.empty()) {
    result["plane_links"] = json::array();
    for (const auto& link : state.plane_links) {
      result["plane_links"].push_back({{"name", link.name},
                                       {"from_node", link.from_node},
                                       {"to_node", link.to_node},
                                       {"port", link.port},
                                       {"to_address", link.to_address}});
      if (!link.key.empty()) {
        result["plane_links"].back()["key"] = link.key;
      }
    }
  }

  return result;
}

DesiredState DesiredStateFromJson(const json& value) {
  if (IsDesiredStateV2(value)) {
    return DesiredStateV2Renderer::Render(value);
  }

  DesiredState state;
  state.plane_name = value.at("plane_name").get<std::string>();
  state.plane_shared_disk_name = value.at("plane_shared_disk_name").get<std::string>();
  state.control_root =
      value.value("control_root", "/naim/shared/control/" + state.plane_name);
  state.plane_mode = ParsePlaneMode(value.value("plane_mode", std::string("compute")));
  state.protected_plane = value.value("protected", state.protected_plane);
  state.district = value.value("district", std::string{});
  if (value.contains("models") && value.at("models").is_array() && !value.at("models").empty())
    state.model_members_json = value.at("models").dump();
  if (value.contains("office") && value.at("office").is_object())
    state.office_json = value.at("office").dump();
  state.parent_plane = value.value("parent_plane", std::string{});
  if (value.contains("post_deploy_script") && !value.at("post_deploy_script").is_null()) {
    state.post_deploy_script = value.at("post_deploy_script").get<std::string>();
  }
  if (value.contains("placement_target") && !value.at("placement_target").is_null()) {
    state.placement_target = value.at("placement_target").get<std::string>();
  }
  if (value.contains("bootstrap_model") && value.at("bootstrap_model").is_object()) {
    state.bootstrap_model =
        SettingsCodecs::BootstrapModelSpecFromJson(value.at("bootstrap_model"));
  }
  if (value.contains("interaction") && value.at("interaction").is_object()) {
    state.interaction =
        SettingsCodecs::InteractionSettingsFromJson(value.at("interaction"));
  }
  if (value.contains("skills") && value.at("skills").is_object()) {
    state.skills = SettingsCodecs::SkillsSettingsFromJson(value.at("skills"));
  }
  const auto* browsing_block =
      value.contains("webgateway") && value.at("webgateway").is_object()
          ? &value.at("webgateway")
          : (value.contains("browsing") && value.at("browsing").is_object()
                 ? &value.at("browsing")
                 : nullptr);
  if (browsing_block != nullptr) {
    state.browsing = SettingsCodecs::BrowsingSettingsFromJson(*browsing_block);
  }
  if (value.contains("knowledge") && value.at("knowledge").is_object()) {
    state.knowledge = SettingsCodecs::KnowledgeSettingsFromJson(value.at("knowledge"));
  }
  if (value.contains("features") && value.at("features").is_object()) {
    const auto& features = value.at("features");
    if (features.contains("turboquant") && features.at("turboquant").is_object()) {
      TurboQuantFeatureSpec turboquant;
      const auto& turboquant_json = features.at("turboquant");
      turboquant.enabled = turboquant_json.value("enabled", turboquant.enabled);
      if (turboquant_json.contains("cache_type_k") &&
          !turboquant_json.at("cache_type_k").is_null()) {
        turboquant.cache_type_k = turboquant_json.at("cache_type_k").get<std::string>();
      }
      if (turboquant_json.contains("cache_type_v") &&
          !turboquant_json.at("cache_type_v").is_null()) {
        turboquant.cache_type_v = turboquant_json.at("cache_type_v").get<std::string>();
      }
      state.turboquant = std::move(turboquant);
    }
    if (features.contains("context_compression") &&
        features.at("context_compression").is_object()) {
      ContextCompressionFeatureSpec context_compression;
      const auto& context_compression_json = features.at("context_compression");
      context_compression.enabled = context_compression_json.value(
          "enabled",
          context_compression.enabled);
      context_compression.mode = context_compression_json.value(
          "mode",
          context_compression.mode);
      context_compression.target = context_compression_json.value(
          "target",
          context_compression.target);
      context_compression.memory_priority = context_compression_json.value(
          "memory_priority",
          context_compression.memory_priority);
      state.context_compression = std::move(context_compression);
    }
    if (features.contains("tool_disclosure") &&
        features.at("tool_disclosure").is_object()) {
      const auto& value = features.at("tool_disclosure");
      ToolDisclosureFeatureSpec feature;
      feature.enabled = value.value("enabled", feature.enabled);
      feature.minimum_schema_bytes = value.value("minimum_schema_bytes", feature.minimum_schema_bytes);
      state.tool_disclosure = feature;
    }
    if (features.contains("voice_listener") &&
        features.at("voice_listener").is_object()) {
      VoiceListenerFeatureSpec voice_listener;
      const auto& voice_listener_json = features.at("voice_listener");
      voice_listener.enabled = voice_listener_json.value("enabled", voice_listener.enabled);
      voice_listener.wake_phrase = voice_listener_json.value(
          "wake_phrase",
          voice_listener.wake_phrase);
      voice_listener.language = voice_listener_json.value("language", voice_listener.language);
      if (voice_listener_json.contains("image") &&
          voice_listener_json.at("image").is_string()) {
        voice_listener.image = voice_listener_json.at("image").get<std::string>();
      }
      if (voice_listener_json.contains("model") &&
          voice_listener_json.at("model").is_object()) {
        const auto& model_json = voice_listener_json.at("model");
        const json source_json = model_json.contains("source") && model_json.at("source").is_object()
                                     ? model_json.at("source")
                                     : json::object();
        voice_listener.model.name = model_json.value("name", std::string("whisper"));
        voice_listener.model.source_path = source_json.value("path", std::string{});
        voice_listener.model.source_node_name = source_json.value("node", std::string{});
        if (source_json.contains("paths") && source_json.at("paths").is_array()) {
          voice_listener.model.source_paths =
              source_json.at("paths").get<std::vector<std::string>>();
        }
        if (voice_listener.model.source_paths.empty() &&
            !voice_listener.model.source_path.empty()) {
          voice_listener.model.source_paths.push_back(voice_listener.model.source_path);
        }
        voice_listener.model.mount_path =
            model_json.value("mount_path", std::string("/models/whisper/model.bin"));
        voice_listener.model.env_var =
            model_json.value("env", std::string("WHISPER_MODEL_PATH"));
        voice_listener.model.required = model_json.value("required", true);
      }
      state.voice_listener = std::move(voice_listener);
    }
    if (features.contains("voice_maker") &&
        features.at("voice_maker").is_object()) {
      VoiceMakerFeatureSpec voice_maker;
      const auto& voice_maker_json = features.at("voice_maker");
      voice_maker.enabled = voice_maker_json.value("enabled", voice_maker.enabled);
      voice_maker.prewarm = voice_maker_json.value("prewarm", voice_maker.prewarm);
      voice_maker.prewarm_profile =
          voice_maker_json.value("prewarm_profile", voice_maker.prewarm_profile);
      voice_maker.engine = voice_maker_json.value("engine", voice_maker.engine);
      voice_maker.language = voice_maker_json.value("language", voice_maker.language);
      voice_maker.voice_profile =
          voice_maker_json.value("voice_profile", voice_maker.voice_profile);
      if (voice_maker_json.contains("supported_languages") &&
          voice_maker_json.at("supported_languages").is_array()) {
        voice_maker.supported_languages =
            voice_maker_json.at("supported_languages").get<std::vector<std::string>>();
      }
      voice_maker.codec_chunk_frames = voice_maker_json.value(
          "codec_chunk_frames", voice_maker.codec_chunk_frames);
      voice_maker.initial_codec_chunk_frames = voice_maker_json.value(
          "initial_codec_chunk_frames", voice_maker.initial_codec_chunk_frames);
      if (voice_maker_json.contains("codec_chunk_ramp") &&
          voice_maker_json.at("codec_chunk_ramp").is_array()) {
        voice_maker.codec_chunk_ramp =
            voice_maker_json.at("codec_chunk_ramp").get<std::vector<int>>();
      }
      voice_maker.codec_left_context_frames = voice_maker_json.value(
          "codec_left_context_frames", voice_maker.codec_left_context_frames);
      voice_maker.active_stream_window = voice_maker_json.value(
          "active_stream_window", voice_maker.active_stream_window);
      voice_maker.max_num_seqs = voice_maker_json.value(
          "max_num_seqs", voice_maker.max_num_seqs);
      if (voice_maker_json.contains("stage_kv_cache_memory_mb") &&
          voice_maker_json.at("stage_kv_cache_memory_mb").is_object()) {
        voice_maker.stage_kv_cache_memory_mb =
            voice_maker_json.at("stage_kv_cache_memory_mb")
                .get<std::map<std::string, int>>();
      }
      voice_maker.output_format = voice_maker_json.value("format", voice_maker.output_format);
      if (voice_maker_json.contains("image") &&
          voice_maker_json.at("image").is_string()) {
        voice_maker.image = voice_maker_json.at("image").get<std::string>();
      }
      if (voice_maker_json.contains("model") &&
          voice_maker_json.at("model").is_object()) {
        const auto& model_json = voice_maker_json.at("model");
        const json source_json = model_json.contains("source") && model_json.at("source").is_object()
                                     ? model_json.at("source")
                                     : json::object();
        voice_maker.model.name = model_json.value("name", std::string("qwen3-tts"));
        voice_maker.model.source_path = source_json.value("path", std::string{});
        voice_maker.model.source_node_name = source_json.value("node", std::string{});
        if (source_json.contains("paths") && source_json.at("paths").is_array()) {
          voice_maker.model.source_paths =
              source_json.at("paths").get<std::vector<std::string>>();
        }
        if (voice_maker.model.source_paths.empty() &&
            !voice_maker.model.source_path.empty()) {
          voice_maker.model.source_paths.push_back(voice_maker.model.source_path);
        }
        voice_maker.model.mount_path =
            model_json.value("mount_path", std::string("/models/qwen3-tts"));
        voice_maker.model.env_var =
            model_json.value("env", std::string("QWEN3_TTS_MODEL_PATH"));
        voice_maker.model.required = model_json.value("required", true);
      }
      state.voice_maker = std::move(voice_maker);
    }
    if (features.contains("secured_connection") &&
        features.at("secured_connection").is_object()) {
      SecuredConnectionFeatureSpec secured_connection;
      const auto& secured_connection_json = features.at("secured_connection");
      secured_connection.enabled =
          secured_connection_json.value("enabled", secured_connection.enabled);
      if (secured_connection_json.contains("user_ids") &&
          secured_connection_json.at("user_ids").is_array()) {
        secured_connection.user_ids =
            secured_connection_json.at("user_ids").get<std::vector<std::string>>();
      }
      state.secured_connection = std::move(secured_connection);
      if (state.secured_connection->enabled) {
        state.protected_plane = true;
      }
    }
  }
  if (value.contains("app_host") && value.at("app_host").is_object()) {
    state.app_host =
        SettingsCodecs::ExternalAppHostConfigFromJson(value.at("app_host"));
  }

  if (value.contains("inference") && value.at("inference").is_object()) {
    const auto& inference = value.at("inference");
    state.inference.primary_infer_node =
        inference.value("primary_infer_node", state.inference.primary_infer_node);
    state.inference.gpu_backend =
        inference.value("gpu_backend", state.inference.gpu_backend);
    state.inference.gpu_backend_by_node = inference.value(
        "gpu_backend_by_node", std::map<std::string, std::string>{});
    state.inference.infer_backend_images = inference.value(
        "infer_backend_images", std::map<std::string, std::string>{});
    state.inference.worker_backend_images = inference.value(
        "worker_backend_images", std::map<std::string, std::string>{});
    state.inference.runtime_engine =
        inference.value("runtime_engine", state.inference.runtime_engine);
    state.inference.data_parallel_mode =
        inference.value("data_parallel_mode", state.inference.data_parallel_mode);
    state.inference.data_parallel_lb_mode =
        inference.value("data_parallel_lb_mode", state.inference.data_parallel_lb_mode);
    state.inference.api_server_count =
        inference.value("api_server_count", state.inference.api_server_count);
    state.inference.worker_group_id =
        inference.value("worker_group_id", state.inference.worker_group_id);
    state.inference.distributed_backend =
        inference.value("distributed_backend", state.inference.distributed_backend);
    state.inference.worker_selection_policy =
        inference.value("worker_selection_policy", state.inference.worker_selection_policy);
    state.inference.net_if = inference.value("net_if", state.inference.net_if);
    state.inference.models_root =
        inference.value("models_root", state.inference.models_root);
    state.inference.model_cache_dir =
        inference.value("model_cache_dir", state.inference.model_cache_dir);
    state.inference.runtime_log_dir =
        inference.value("runtime_log_dir", state.inference.runtime_log_dir);
    state.inference.api_port =
        inference.value(
            "api_port",
            inference.value("llama_port", state.inference.api_port));
    state.inference.max_model_len =
        inference.value(
            "max_model_len",
            inference.value("llama_ctx_size", state.inference.max_model_len));
    state.inference.tensor_parallel_size =
        inference.value("tensor_parallel_size", state.inference.tensor_parallel_size);
    state.inference.pipeline_parallel_size =
        inference.value("pipeline_parallel_size", state.inference.pipeline_parallel_size);
    state.inference.enable_expert_parallel =
        inference.value("enable_expert_parallel", state.inference.enable_expert_parallel);
    state.inference.max_num_seqs =
        inference.value("max_num_seqs", state.inference.max_num_seqs);
    state.inference.max_num_batched_tokens = inference.value(
        "max_num_batched_tokens", state.inference.max_num_batched_tokens);
    state.inference.gpu_memory_utilization =
        inference.value(
            "gpu_memory_utilization",
            state.inference.gpu_memory_utilization);
    state.inference.kv_cache_memory_bytes =
        inference.value("kv_cache_memory_bytes", state.inference.kv_cache_memory_bytes);
    state.inference.enforce_eager =
        inference.value("enforce_eager", state.inference.enforce_eager);
    state.inference.dtype =
        inference.value("dtype", state.inference.dtype);
    state.inference.tokenizer_mode =
        inference.value("tokenizer_mode", state.inference.tokenizer_mode);
    state.inference.quantization =
        inference.value("quantization", state.inference.quantization);
    state.inference.quantization_config =
        inference.value("quantization_config", state.inference.quantization_config);
    state.inference.kv_cache_dtype =
        inference.value("kv_cache_dtype", state.inference.kv_cache_dtype);
    state.inference.calculate_kv_scales =
        inference.value("calculate_kv_scales", state.inference.calculate_kv_scales);
    state.inference.enable_prefix_caching =
        inference.value("enable_prefix_caching", state.inference.enable_prefix_caching);
    state.inference.prefix_match_unit =
        inference.value("prefix_match_unit", state.inference.prefix_match_unit);
    if (inference.contains("speculative_config") && inference.at("speculative_config").is_object()) {
      state.inference.speculative_config_json = inference.at("speculative_config").dump();
    }
    if (inference.contains("compilation_config") && inference.at("compilation_config").is_object()) {
      state.inference.compilation_config_json = inference.at("compilation_config").dump();
    }
    state.inference.reasoning_parser =
        inference.value("reasoning_parser", state.inference.reasoning_parser);
    state.inference.reasoning_end_text = inference.value(
        "reasoning_end_text", state.inference.reasoning_end_text);
    state.inference.tool_call_parser =
        inference.value("tool_call_parser", state.inference.tool_call_parser);
    state.inference.enable_auto_tool_choice =
        inference.value("enable_auto_tool_choice", state.inference.enable_auto_tool_choice);
    state.inference.language_model_only =
        inference.value("language_model_only", state.inference.language_model_only);
    state.inference.vllm_fp8_scale_artifact =
        inference.value("vllm_fp8_scale_artifact", state.inference.vllm_fp8_scale_artifact);
    state.inference.vllm_fp8_scale_policy =
        inference.value("vllm_fp8_scale_policy", state.inference.vllm_fp8_scale_policy);
    state.inference.vllm_tuned_config_folder =
        inference.value("vllm_tuned_config_folder", state.inference.vllm_tuned_config_folder);
    state.inference.moe_backend =
        inference.value("moe_backend", state.inference.moe_backend);
    state.inference.attention_backend =
        inference.value("attention_backend", state.inference.attention_backend);
    state.inference.gdn_prefill_backend =
        inference.value("gdn_prefill_backend", state.inference.gdn_prefill_backend);
    state.inference.flashinfer_sampler =
        inference.value("flashinfer_sampler", state.inference.flashinfer_sampler);
    state.inference.flashinfer_autotune =
        inference.value("flashinfer_autotune", state.inference.flashinfer_autotune);
    state.inference.trust_remote_code =
        inference.value("trust_remote_code", state.inference.trust_remote_code);
    state.inference.reasoning_parser =
        inference.value("reasoning_parser", state.inference.reasoning_parser);
    state.inference.reasoning_end_text = inference.value(
        "reasoning_end_text", state.inference.reasoning_end_text);
    state.inference.tool_call_parser =
        inference.value("tool_call_parser", state.inference.tool_call_parser);
    state.inference.enable_auto_tool_choice =
        inference.value("enable_auto_tool_choice", state.inference.enable_auto_tool_choice);
    state.inference.language_model_only =
        inference.value("language_model_only", state.inference.language_model_only);
    state.inference.gguf_cache_dir =
        inference.value(
            "gguf_cache_dir",
            inference.value("model_cache_dir", state.inference.gguf_cache_dir));
    state.inference.infer_log_dir =
        inference.value(
            "infer_log_dir",
            inference.value("runtime_log_dir", state.inference.infer_log_dir));
    state.inference.llama_port =
        inference.value(
            "llama_port",
            inference.value("api_port", state.inference.llama_port));
    state.inference.llama_ctx_size =
        inference.value(
            "llama_ctx_size",
            inference.value("max_model_len", state.inference.llama_ctx_size));
    state.inference.llama_threads =
        inference.value("llama_threads", state.inference.llama_threads);
    state.inference.llama_gpu_layers =
        inference.value("llama_gpu_layers", state.inference.llama_gpu_layers);
    state.inference.inference_healthcheck_retries = inference.value(
        "inference_healthcheck_retries",
        state.inference.inference_healthcheck_retries);
    state.inference.inference_healthcheck_interval_sec = inference.value(
        "inference_healthcheck_interval_sec",
        state.inference.inference_healthcheck_interval_sec);
    state.inference.rendezvous_port =
        inference.value("rendezvous_port", state.inference.rendezvous_port);
  }
  NormalizeInferenceSettings(&state.inference);
  if (value.contains("worker_group") && value.at("worker_group").is_object()) {
    state.worker_group = RuntimeCodecs::WorkerGroupSpecFromJson(value.at("worker_group"));
  }
  if (state.worker_group.group_id.empty()) {
    state.worker_group.group_id = state.inference.worker_group_id;
  }
  if (state.worker_group.group_id.empty()) {
    state.worker_group.group_id = state.plane_name + "-workers";
  }
  if (state.worker_group.distributed_backend.empty()) {
    state.worker_group.distributed_backend = state.inference.distributed_backend;
  }
  if (state.worker_group.worker_selection_policy.empty()) {
    state.worker_group.worker_selection_policy = state.inference.worker_selection_policy;
  }
  if (state.worker_group.rendezvous_port <= 0) {
    state.worker_group.rendezvous_port = state.inference.rendezvous_port;
  }

  if (value.contains("gateway") && value.at("gateway").is_object()) {
    const auto& gateway = value.at("gateway");
    state.gateway.listen_host =
        gateway.value("listen_host", state.gateway.listen_host);
    state.gateway.listen_port =
        gateway.value("listen_port", state.gateway.listen_port);
    state.gateway.server_name =
        gateway.value("server_name", state.gateway.server_name);
  }

  for (const auto& gpu_node : value.value("runtime_gpu_nodes", json::array())) {
    state.runtime_gpu_nodes.push_back(RuntimeCodecs::RuntimeGpuNodeFromJson(gpu_node));
  }
  for (const auto& node : value.value("nodes", json::array())) {
    state.nodes.push_back(RuntimeCodecs::NodeInventoryFromJson(node));
  }
  for (const auto& disk : value.value("disks", json::array())) {
    state.disks.push_back(RuntimeCodecs::DiskSpecFromJson(disk));
  }
  for (const auto& instance : value.value("instances", json::array())) {
    state.instances.push_back(RuntimeCodecs::InstanceSpecFromJson(instance));
  }
  for (const auto& item : value.value("plane_links", json::array())) {
    PlaneLinkSpec link;
    link.name = item.value("name", std::string{});
    link.from_node = item.value("from_node", std::string{});
    link.to_node = item.value("to_node", std::string{});
    link.port = item.value("port", 0);
    link.to_address = item.value("to_address", std::string{});
    link.key = item.value("key", std::string{});
    state.plane_links.push_back(std::move(link));
  }

  if (state.worker_group.members.empty()) {
    if (!state.runtime_gpu_nodes.empty()) {
      int next_rank = 0;
      for (const auto& gpu_node : state.runtime_gpu_nodes) {
        WorkerGroupMemberSpec member;
        member.name = gpu_node.name;
        member.node_name = gpu_node.node_name;
        member.gpu_device = gpu_node.gpu_device;
        member.rank = next_rank++;
        member.gpu_fraction = gpu_node.gpu_fraction;
        member.share_mode = gpu_node.share_mode;
        member.priority = gpu_node.priority;
        member.preemptible = gpu_node.preemptible;
        member.memory_cap_mb = gpu_node.memory_cap_mb;
        member.enabled = gpu_node.enabled;
        member.leader = member.rank == 0;
        state.worker_group.members.push_back(std::move(member));
      }
    } else {
      int next_rank = 0;
      for (const auto& instance : state.instances) {
        if (instance.role != InstanceRole::Worker) {
          continue;
        }
        WorkerGroupMemberSpec member;
        member.name = instance.name;
        member.node_name = instance.node_name;
        member.gpu_device = instance.gpu_device.value_or("");
        member.rank = next_rank++;
        member.gpu_fraction = instance.gpu_fraction;
        member.share_mode = instance.share_mode;
        member.priority = instance.priority;
        member.preemptible = instance.preemptible;
        member.memory_cap_mb = instance.memory_cap_mb;
        member.enabled = true;
        member.leader = member.rank == 0;
        state.worker_group.members.push_back(std::move(member));
      }
    }
  }
  if (state.worker_group.expected_workers <= 0) {
    state.worker_group.expected_workers =
        DefaultWorkersPerReplica(
            state.inference,
            EligibleWorkerMemberCount(state.worker_group));
  }
  if (state.worker_group.infer_instance_name.empty()) {
    for (const auto& instance : state.instances) {
      if (instance.role == InstanceRole::Infer) {
        state.worker_group.infer_instance_name = instance.name;
        break;
      }
    }
  }
  if (state.worker_group.rendezvous_host.empty()) {
    state.worker_group.rendezvous_host = state.worker_group.infer_instance_name;
  }
  for (auto& member : state.worker_group.members) {
    if (member.infer_instance_name.empty()) {
      member.infer_instance_name = state.worker_group.infer_instance_name;
    }
  }
  ValidateReplicaPacking(state.inference, state.worker_group);
  AssignReplicaTopology(state.inference, &state.worker_group);

  return state;
}

// The links of the replicas of the gateway infer on other nodes. Only a full
// state has all replicas. A node slice keeps the links it got.
std::vector<PlaneLinkSpec> PlaneLinksOf(const DesiredState& state) {
  const auto gateway = std::find_if(
      state.instances.begin(), state.instances.end(), [](const InstanceSpec& instance) {
        return instance.role == InstanceRole::Infer &&
               instance.environment.count("NAIM_REPLICA_UPSTREAMS") > 0;
      });
  if (gateway == state.instances.end()) {
    return state.plane_links;
  }
  std::vector<PlaneLinkSpec> links;
  std::istringstream upstreams(gateway->environment.at("NAIM_REPLICA_UPSTREAMS"));
  for (std::string url; std::getline(upstreams, url, ',');) {
    // "http://<replica>:<port>"
    const std::size_t start = url.find("://");
    const std::string authority = url.substr(start == std::string::npos ? 0 : start + 3);
    const std::size_t colon = authority.rfind(':');
    if (colon == std::string::npos) {
      continue;
    }
    const std::string name = authority.substr(0, colon);
    const auto replica = std::find_if(
        state.instances.begin(), state.instances.end(),
        [&](const InstanceSpec& instance) { return instance.name == name; });
    if (replica == state.instances.end()) {
      return state.plane_links;
    }
    if (replica->node_name == gateway->node_name) {
      continue;
    }
    PlaneLinkSpec link;
    link.name = name;
    link.from_node = gateway->node_name;
    link.to_node = replica->node_name;
    link.port = std::stoi(authority.substr(colon + 1));
    links.push_back(std::move(link));
  }
  return links;
}

}  // namespace

DesiredState SliceDesiredStateForNode(
    const DesiredState& state,
    const std::string& node_name) {
  DesiredState result;
  result.plane_name = state.plane_name;
  result.plane_shared_disk_name = state.plane_shared_disk_name;
  result.control_root = state.control_root;
  result.plane_mode = state.plane_mode;
  result.protected_plane = state.protected_plane;
  result.district = state.district;
  result.model_members_json = state.model_members_json;
  result.office_json = state.office_json;
  result.parent_plane = state.parent_plane;
  result.post_deploy_script = state.post_deploy_script;
  result.placement_target = state.placement_target;
  result.bootstrap_model = state.bootstrap_model;
  result.interaction = state.interaction;
  result.skills = state.skills;
  result.browsing = state.browsing;
  result.turboquant = state.turboquant;
  result.context_compression = state.context_compression;
  result.tool_disclosure = state.tool_disclosure;
  result.secured_connection = state.secured_connection;
  result.app_host = state.app_host;
  result.inference = state.inference;
  result.worker_group = state.worker_group;
  result.gateway = state.gateway;
  result.runtime_gpu_nodes = state.runtime_gpu_nodes;

  for (const auto& node : state.nodes) {
    if (node.name == node_name) {
      result.nodes.push_back(node);
    }
  }
  for (const auto& disk : state.disks) {
    if (disk.node_name == node_name) {
      result.disks.push_back(disk);
    }
  }
  for (const auto& instance : state.instances) {
    if (instance.node_name == node_name) {
      result.instances.push_back(instance);
    }
  }
  for (const auto& link : PlaneLinksOf(state)) {
    if (link.from_node == node_name || link.to_node == node_name) {
      result.plane_links.push_back(link);
    }
  }

  if (result.nodes.empty()) {
    throw std::runtime_error("node '" + node_name + "' not found in desired state");
  }

  return result;
}

DesiredState ResolvePlacementTargetAliases(DesiredState state) {
  const std::string resolved_target = ResolvePlacementTargetAliasValue(state.placement_target);
  if (resolved_target.empty()) {
    return state;
  }

  // With placement.worker_nodes the target names the execution node and the
  // other nodes are real node names: nothing to rename.
  if (CollectPlacementReferencedNodes(state).size() > 1) {
    return state;
  }

  if (!state.inference.primary_infer_node.empty()) {
    state.inference.primary_infer_node = resolved_target;
  }
  for (auto& node : state.nodes) {
    node.name = resolved_target;
  }
  for (auto& disk : state.disks) {
    disk.node_name = resolved_target;
  }
  for (auto& instance : state.instances) {
    instance.node_name = resolved_target;
  }
  for (auto& gpu_node : state.runtime_gpu_nodes) {
    gpu_node.node_name = resolved_target;
  }
  for (auto& member : state.worker_group.members) {
    member.node_name = resolved_target;
  }
  return state;
}

nlohmann::json DesiredStateDocument(const DesiredState& state) {
  return DesiredStateToJson(state);
}

DesiredState ReadDesiredStateDocument(const nlohmann::json& document) {
  return ResolvePlacementTargetAliases(DesiredStateFromJson(document));
}

std::string SerializeDesiredStateJson(const DesiredState& state) {
  return DesiredStateDocument(state).dump(2);
}

std::string SerializeDesiredStateV2Json(const DesiredState& state) {
  return DesiredStateV2Projector::Project(state).dump(2);
}

DesiredState DeserializeDesiredStateJson(const std::string& json_text) {
  return ReadDesiredStateDocument(json::parse(json_text));
}

std::optional<DesiredState> LoadDesiredStateJson(const std::string& path) {
  if (!std::filesystem::exists(path)) {
    return std::nullopt;
  }

  std::ifstream input(path);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open desired state file: " + path);
  }

  json value;
  input >> value;
  if (!IsDesiredStateV2(value)) {
    throw std::runtime_error(
        "desired state file must use version=2 and desired-state.v2.json");
  }

  DesiredStateV2Validator::RequirePlaneMode(value);
  return ResolvePlacementTargetAliases(DesiredStateV2Renderer::Render(value));
}

void SaveDesiredStateJson(const DesiredState& state, const std::string& path) {
  const std::filesystem::path file_path(path);
  if (file_path.has_parent_path()) {
    std::filesystem::create_directories(file_path.parent_path());
  }

  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output.is_open()) {
    throw std::runtime_error("failed to open desired state file for write: " + path);
  }

  output << SerializeDesiredStateV2Json(state) << "\n";
  if (!output.good()) {
    throw std::runtime_error("failed to write desired state file: " + path);
  }

}


namespace {
json ToJsonDelegatedOwner(const PlaneDelegatedOwnerSurface &owner) {
  return json{
      {"id", owner.id},
      {"username", owner.username},
      {"role", owner.role},
  };
}

PlaneDelegatedOwnerSurface DelegatedOwnerFromJson(const json &value) {
  PlaneDelegatedOwnerSurface owner;
  if (!value.is_object()) {
    return owner;
  }
  owner.id = value.value("id", owner.id);
  owner.username = value.value("username", owner.username);
  owner.role = value.value("role", owner.role);
  return owner;
}

json ToJsonKnowledgeRef(const PlaneKnowledgeRef &ref) {
  return json{
      {"service_id", ref.service_id},
      {"schema_version", ref.schema_version},
      {"index_epoch", ref.index_epoch},
      {"lineage_id", ref.lineage_id},
      {"head_event_hash", ref.head_event_hash},
      {"latest_event_sequence", ref.latest_event_sequence},
  };
}

PlaneKnowledgeRef KnowledgeRefFromJson(const json &value) {
  PlaneKnowledgeRef ref;
  if (!value.is_object()) {
    return ref;
  }
  ref.service_id = value.value("service_id", ref.service_id);
  ref.schema_version = value.value("schema_version", ref.schema_version);
  ref.index_epoch = value.value("index_epoch", ref.index_epoch);
  ref.lineage_id = value.value("lineage_id", ref.lineage_id);
  ref.head_event_hash = value.value("head_event_hash", ref.head_event_hash);
  ref.latest_event_sequence =
      value.value("latest_event_sequence", ref.latest_event_sequence);
  return ref;
}

json ToJsonSkillBinding(const PlaneSkillBindingRecord &binding) {
  return json{
      {"plane_name", binding.plane_name},
      {"skill_id", binding.skill_id},
      {"enabled", binding.enabled},
      {"session_ids", binding.session_ids},
      {"naim_links", binding.naim_links},
      {"allowed_effects", binding.allowed_effects},
  };
}

PlaneSkillBindingRecord SkillBindingFromJson(const json &value) {
  PlaneSkillBindingRecord binding;
  if (!value.is_object()) {
    return binding;
  }
  binding.plane_name = value.value("plane_name", binding.plane_name);
  binding.skill_id = value.value("skill_id", binding.skill_id);
  binding.enabled = value.value("enabled", binding.enabled);
  if (value.contains("session_ids") && value.at("session_ids").is_array()) {
    binding.session_ids =
        value.at("session_ids").get<std::vector<std::string>>();
  }
  if (value.contains("naim_links") && value.at("naim_links").is_array()) {
    binding.naim_links =
        value.at("naim_links").get<std::vector<std::string>>();
  }
  if (value.contains("allowed_effects") &&
      value.at("allowed_effects").is_array()) {
    binding.allowed_effects =
        value.at("allowed_effects").get<std::vector<std::string>>();
  }
  return binding;
}
}  // namespace

std::string SerializePlaneMigrationBundleJson(const PlaneMigrationBundle &state) {
  json value = json::object();

  value["plane"] = ToJson(state.plane);
  // Legacy full owner record kept for backward-compatible readers only.
  if (state.owner_user.has_value()) {
    value["owner_user"] = ToJson(state.owner_user.value());
  }
  if (state.owner_surface.has_value()) {
    value["owner_surface"] = ToJsonDelegatedOwner(*state.owner_surface);
  }

  auto skills = json::array();
  for (const auto &skill : state.skills) {
    skills.push_back(EncodeSkillRecord(skill));
  }
  value["skills"] = std::move(skills);
  auto versions = json::array();
  for (const auto &version : state.skill_versions) {
    versions.push_back(EncodeSkillVersion(version));
  }
  value["skill_versions"] = std::move(versions);

  auto bindings = json::array();
  for (const auto &binding : state.skill_bindings) {
    bindings.push_back(ToJsonSkillBinding(binding));
  }
  value["skill_bindings"] = std::move(bindings);

  auto refs = json::array();
  for (const auto &ref : state.knowledge_refs) {
    refs.push_back(ToJsonKnowledgeRef(ref));
  }
  value["knowledge_refs"] = std::move(refs);

  // Sanitized full v2 desired state produced by SerializeDesiredStateV2Json
  // on the sender side (existing codec is only called, never modified).
  if (!state.desired_state_v2_json.empty()) {
    const json desired = json::parse(
        state.desired_state_v2_json, nullptr, /*allow_exceptions=*/false);
    value["desired_state_v2"] =
        desired.is_discarded() ? json(state.desired_state_v2_json) : desired;
  }
  value["desired_generation"] = state.desired_generation;

  return value.dump();
}

PlaneMigrationBundle DserializePlaneMigrationBundleJson(const std::string &json_text) {
  PlaneMigrationBundle bundle;

  if (json_text.empty()) {
    return bundle;
  }

  // Parse raw JSON string safely without throwing exceptions
  const json value = json::parse(json_text, nullptr, /*allow_exceptions=*/false);
  if (value.is_discarded() || !value.is_object()) {
    return bundle;
  }

  // Parse plane record
  if (value.contains("plane") && value.at("plane").is_object()) {
    bundle.plane = PlaneRecordFromJson(value.at("plane"));
  }

  // Parse optional owner user record
  if (value.contains("owner_user") && value.at("owner_user").is_object()) {
    bundle.owner_user = UserRecordFromJson(value.at("owner_user"));
  }

  // Skills and their current versions use the canonical storage format.
  if (value.contains("skills") && value.at("skills").is_array()) {
    bundle.skills.reserve(value.at("skills").size());
    for (const auto &skill_json : value.at("skills")) {
      bundle.skills.push_back(DecodeSkillRecord(skill_json));
    }
  }
  if (value.contains("skill_versions") && value.at("skill_versions").is_array()) {
    for (const auto &version_json : value.at("skill_versions")) {
      bundle.skill_versions.push_back(DecodeSkillVersion(version_json));
    }
  }

  // Delegation-only additive fields (absent in legacy bundles -> defaults).
  if (value.contains("owner_surface") && value.at("owner_surface").is_object()) {
    bundle.owner_surface = DelegatedOwnerFromJson(value.at("owner_surface"));
  }
  if (value.contains("skill_bindings") && value.at("skill_bindings").is_array()) {
    bundle.skill_bindings.reserve(value.at("skill_bindings").size());
    for (const auto &binding_json : value.at("skill_bindings")) {
      if (binding_json.is_object()) {
        bundle.skill_bindings.push_back(SkillBindingFromJson(binding_json));
      }
    }
  }
  if (value.contains("knowledge_refs") && value.at("knowledge_refs").is_array()) {
    bundle.knowledge_refs.reserve(value.at("knowledge_refs").size());
    for (const auto &ref_json : value.at("knowledge_refs")) {
      if (ref_json.is_object()) {
        bundle.knowledge_refs.push_back(KnowledgeRefFromJson(ref_json));
      }
    }
  }
  if (value.contains("desired_state_v2")) {
    const auto &desired = value.at("desired_state_v2");
    bundle.desired_state_v2_json =
        desired.is_string() ? desired.get<std::string>() : desired.dump();
  }
  bundle.desired_generation = value.value("desired_generation", bundle.desired_generation);

  return bundle;
}

}  // namespace naim
