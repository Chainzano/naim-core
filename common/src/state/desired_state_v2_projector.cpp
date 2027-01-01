#include "naim/state/desired_state_v2_projector.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

#include "naim/state/desired_state_placement_resolver.h"
#include "naim/state/desired_state_v2_projector_support.h"
#include "naim/state/state_json_settings_codecs.h"
#include "naim/state/worker_group_topology.h"

namespace naim {

namespace {

using ProjectorSupport = DesiredStateV2ProjectorSupport;

constexpr int kDefaultSharedDiskSizeGb = ProjectorSupport::kDefaultSharedDiskSizeGb;
constexpr double kDefaultVoiceModuleGpuFraction = 0.2;
constexpr int kDefaultVoiceModuleGpuPriority = 50;
constexpr double kDefaultVoiceMakerGpuFraction = 0.25;
constexpr int kDefaultVoiceMakerGpuPriority = 45;
constexpr std::string_view kDefaultInferImage = ProjectorSupport::kDefaultInferImage;
constexpr std::string_view kDefaultSkillsImage = ProjectorSupport::kDefaultSkillsImage;
constexpr std::string_view kDefaultWebGatewayImage =
    ProjectorSupport::kDefaultWebGatewayImage;
constexpr std::string_view kDefaultInferCommand = ProjectorSupport::kDefaultInferCommand;
constexpr std::string_view kDefaultWorkerCommand = ProjectorSupport::kDefaultWorkerCommand;
constexpr std::string_view kDefaultSkillsCommand = ProjectorSupport::kDefaultSkillsCommand;
constexpr std::string_view kDefaultWebGatewayCommand =
    ProjectorSupport::kDefaultWebGatewayCommand;

}  // namespace

nlohmann::json DesiredStateV2Projector::Project(const DesiredState& state) {
  return DesiredStateV2Projector(state).ProjectJson();
}

DesiredStateV2Projector::DesiredStateV2Projector(const DesiredState& state) : state_(state) {}

nlohmann::json DesiredStateV2Projector::ProjectJson() {
  value_ = nlohmann::json::object();
  value_["version"] = 2;
  CollectInstancesAndDisks();
  ProjectIdentity();
  ProjectPlacement();
  ProjectFeatures();
  ProjectHooks();
  ProjectModel();
  ProjectInteraction();
  ProjectRuntime();
  ProjectNetwork();
  ProjectInfer();
  ProjectWorker();
  ProjectApp();
  ProjectSkills();
  ProjectBrowsing();
  ProjectKnowledge();
  ProjectVoiceListener();
  ProjectVoiceMaker();
  ProjectResources();
  return value_;
}

void DesiredStateV2Projector::CollectInstancesAndDisks() {
  infer_instance_ = FindInstance(InstanceRole::Infer);
  app_instance_ = FindInstance(InstanceRole::App);
  app_instances_ = FindInstances(InstanceRole::App);
  skills_instance_ = FindInstance(InstanceRole::Skills);
  browsing_instance_ = FindInstance(InstanceRole::Browsing);
  voice_module_instance_ = FindInstance(InstanceRole::VoiceModule);
  voice_maker_instance_ = FindInstance(InstanceRole::VoiceMaker);
  worker_instances_ = FindWorkerInstances();
  shared_disk_ = FindSharedDisk();
}

void DesiredStateV2Projector::ProjectIdentity() {
  value_["plane_name"] = state_.plane_name;
  value_["plane_mode"] = ToString(state_.plane_mode);
  if (state_.protected_plane ||
      (state_.secured_connection.has_value() && state_.secured_connection->enabled)) {
    value_["protected"] = true;
  }
  if (!state_.district.empty())
    value_["district"] = state_.district;
  if (!state_.model_members_json.empty())
    value_["models"] = nlohmann::json::parse(state_.model_members_json);
  if (!state_.office_json.empty())
    value_["office"] = nlohmann::json::parse(state_.office_json);
  if (!state_.parent_plane.empty())
    value_["parent_plane"] = state_.parent_plane;
}

void DesiredStateV2Projector::ProjectPlacement() {
  nlohmann::json placement = nlohmann::json::object();
  if (state_.placement_target.has_value() && !state_.placement_target->empty()) {
    constexpr std::string_view kNodePrefix = "node:";
    if (state_.placement_target->rfind(kNodePrefix, 0) == 0) {
      placement["execution_node"] = state_.placement_target->substr(kNodePrefix.size());
    }
  }
  const std::string execution_node = DefaultNodeName();
  const bool workers_on_other_nodes = std::any_of(
      worker_instances_.begin(), worker_instances_.end(), [&](const auto* worker_instance) {
        return worker_instance->node_name != execution_node;
      });
  // A state without a placement target still has its nodes. Keep a node that
  // is not the local default, so that the rendered state uses the same node.
  if (!placement.contains("execution_node") &&
      (workers_on_other_nodes || execution_node != "local-hostd")) {
    placement["execution_node"] = execution_node;
  }
  // A service on another node than its default node goes to placement.services.
  // Skills and webgateway follow the app; interaction and office follow infer.
  nlohmann::json services = nlohmann::json::object();
  std::string app_node = execution_node;
  if (app_instance_ != nullptr) {
    if (app_instance_->app_gpu_placement.has_value()) {
      const auto& fallback = app_instance_->app_gpu_placement->fallback_node;
      if (!fallback.empty()) {
        app_node = fallback;
      }
    } else {
      app_node = app_instance_->node_name;
    }
  }
  if (app_node != execution_node && !state_.app_host.has_value()) {
    services["app"] = app_node;
  }
  const auto add_service = [&](const char* service, const InstanceSpec* instance,
                               const std::string& default_node) {
    if (instance != nullptr && instance->node_name != default_node) {
      services[service] = instance->node_name;
    }
  };
  add_service("skills", skills_instance_, app_node);
  add_service("webgateway", browsing_instance_, app_node);
  add_service("interaction", FindInstance(InstanceRole::Interaction), execution_node);
  add_service("office", FindInstance(InstanceRole::Office), execution_node);
  if (!services.empty()) {
    if (!placement.contains("execution_node")) {
      placement["execution_node"] = execution_node;
    }
    placement["services"] = std::move(services);
  }
  if (workers_on_other_nodes) {
    nlohmann::json worker_nodes = nlohmann::json::array();
    for (const auto* worker_instance : worker_instances_) {
      worker_nodes.push_back(worker_instance->node_name);
    }
    placement["worker_nodes"] = std::move(worker_nodes);
  }
  if (state_.app_host.has_value()) {
    nlohmann::json app_host = {
        {"address", state_.app_host->address},
    };
    if (state_.app_host->ssh_key_path.has_value() && !state_.app_host->ssh_key_path->empty()) {
      app_host["ssh_key_path"] = *state_.app_host->ssh_key_path;
    }
    if (state_.app_host->username.has_value() && !state_.app_host->username->empty()) {
      app_host["username"] = *state_.app_host->username;
    }
    if (state_.app_host->password.has_value() && !state_.app_host->password->empty()) {
      app_host["password"] = *state_.app_host->password;
    }
    placement["app_host"] = std::move(app_host);
  }
  if (!placement.empty()) {
    value_["placement"] = std::move(placement);
  }
}

void DesiredStateV2Projector::ProjectFeatures() {
  if (!state_.context_compression.has_value() &&
      !state_.tool_disclosure.has_value() &&
      !state_.voice_listener.has_value() && !state_.voice_maker.has_value() &&
      !state_.secured_connection.has_value()) {
    return;
  }
  nlohmann::json features = nlohmann::json::object();
  if (state_.context_compression.has_value()) {
    features["context_compression"] = {
        {"enabled", state_.context_compression->enabled},
        {"mode", state_.context_compression->mode},
        {"target", state_.context_compression->target},
        {"memory_priority", state_.context_compression->memory_priority},
    };
  }
  if (state_.tool_disclosure.has_value()) {
    features["tool_disclosure"] = {
        {"enabled", state_.tool_disclosure->enabled},
        {"minimum_schema_bytes", state_.tool_disclosure->minimum_schema_bytes},
    };
  }
  if (state_.voice_listener.has_value()) {
    const auto& voice = *state_.voice_listener;
    nlohmann::json source = {
        {"type", "library"},
        {"path", voice.model.source_path},
    };
    if (!voice.model.source_node_name.empty()) {
      source["node"] = voice.model.source_node_name;
    }
    if (!voice.model.source_paths.empty() &&
        !(voice.model.source_paths.size() == 1 &&
          voice.model.source_paths.front() == voice.model.source_path)) {
      source["paths"] = voice.model.source_paths;
    }
    nlohmann::json model = {
        {"name", voice.model.name.empty() ? std::string("whisper") : voice.model.name},
        {"source", std::move(source)},
        {"mount_path", voice.model.mount_path},
        {"env", voice.model.env_var.empty() ? std::string("WHISPER_MODEL_PATH")
                                             : voice.model.env_var},
        {"required", voice.model.required},
    };
    nlohmann::json voice_json = {
        {"enabled", voice.enabled},
        {"wake_phrase", voice.wake_phrase},
        {"language", voice.language},
        {"model", std::move(model)},
    };
    if (voice.image.has_value() && !voice.image->empty()) {
      voice_json["image"] = *voice.image;
    } else if (voice_module_instance_ != nullptr &&
               voice_module_instance_->image != ProjectorSupport::kDefaultVoiceModuleImage) {
      voice_json["image"] = voice_module_instance_->image;
    }
    features["voice_listener"] = std::move(voice_json);
  }
  if (state_.voice_maker.has_value()) {
    const auto& voice = *state_.voice_maker;
    nlohmann::json source = {
        {"type", "library"},
        {"path", voice.model.source_path},
    };
    if (!voice.model.source_node_name.empty()) {
      source["node"] = voice.model.source_node_name;
    }
    if (!voice.model.source_paths.empty() &&
        !(voice.model.source_paths.size() == 1 &&
          voice.model.source_paths.front() == voice.model.source_path)) {
      source["paths"] = voice.model.source_paths;
    }
    nlohmann::json model = {
        {"name", voice.model.name.empty() ? std::string("qwen3-tts") : voice.model.name},
        {"source", std::move(source)},
        {"mount_path", voice.model.mount_path},
        {"env", voice.model.env_var.empty() ? std::string("QWEN3_TTS_MODEL_PATH")
                                             : voice.model.env_var},
        {"required", voice.model.required},
    };
    nlohmann::json voice_json = {
        {"enabled", voice.enabled},
        {"prewarm", voice.prewarm},
        {"prewarm_profile", voice.prewarm_profile},
        {"engine", voice.engine},
        {"language", voice.language},
        {"voice_profile", voice.voice_profile},
        {"supported_languages", voice.supported_languages},
        {"codec_chunk_frames", voice.codec_chunk_frames},
        {"initial_codec_chunk_frames", voice.initial_codec_chunk_frames},
        {"codec_chunk_ramp", voice.codec_chunk_ramp},
        {"codec_left_context_frames", voice.codec_left_context_frames},
        {"active_stream_window", voice.active_stream_window},
        {"max_num_seqs", voice.max_num_seqs},
        {"stage_kv_cache_memory_mb", voice.stage_kv_cache_memory_mb},
        {"format", voice.output_format},
        {"model", std::move(model)},
    };
    if (voice.image.has_value() && !voice.image->empty()) {
      voice_json["image"] = *voice.image;
    } else if (voice_maker_instance_ != nullptr &&
               voice_maker_instance_->image != ProjectorSupport::kDefaultVoiceMakerImage) {
      voice_json["image"] = voice_maker_instance_->image;
    }
    features["voice_maker"] = std::move(voice_json);
  }
  if (state_.secured_connection.has_value()) {
    features["secured_connection"] = {
        {"enabled", state_.secured_connection->enabled},
        {"user_ids", state_.secured_connection->user_ids},
    };
  }
  value_["features"] = std::move(features);
}

void DesiredStateV2Projector::ProjectKnowledge() {
  if (!state_.knowledge.has_value() || !state_.knowledge->enabled) {
    return;
  }
  const auto& knowledge = *state_.knowledge;
  value_["knowledge"] = {
      {"enabled", knowledge.enabled},
      {"service_id", knowledge.service_id.empty() ? std::string("kv_default")
                                                   : knowledge.service_id},
      {"selection_mode",
       knowledge.selection_mode.empty() ? std::string("latest")
                                        : knowledge.selection_mode},
      {"selected_knowledge_ids", knowledge.selected_knowledge_ids},
      {"context_policy",
       {
           {"include_graph", knowledge.context_policy.include_graph},
           {"max_graph_depth", knowledge.context_policy.max_graph_depth},
           {"token_budget", knowledge.context_policy.token_budget},
       }},
  };
}

void DesiredStateV2Projector::ProjectHooks() {
  if (!state_.post_deploy_script.has_value() || state_.post_deploy_script->empty()) {
    return;
  }
  value_["hooks"] = {
      {"post_deploy_script", AddBundlePrefixIfRelative(*state_.post_deploy_script)},
  };
}

void DesiredStateV2Projector::ProjectModel() {
  if (!state_.bootstrap_model.has_value()) {
    return;
  }

  const auto& model = *state_.bootstrap_model;
  nlohmann::json model_json = nlohmann::json::object();
  model_json["source"] = ProjectModelSource();
  model_json["materialization"] = {
      {"mode", model.materialization_mode},
  };
  if (model.local_path.has_value() && !model.local_path->empty()) {
    model_json["materialization"]["local_path"] = *model.local_path;
  }
  if (model.source_node_name.has_value() && !model.source_node_name->empty()) {
    model_json["materialization"]["source_node_name"] = *model.source_node_name;
  }
  if (!model.source_paths.empty()) {
    model_json["materialization"]["source_paths"] = model.source_paths;
  }
  if (model.source_format.has_value() && !model.source_format->empty()) {
    model_json["materialization"]["source_format"] = *model.source_format;
  }
  if (model.source_quantization.has_value() && !model.source_quantization->empty()) {
    model_json["materialization"]["source_quantization"] = *model.source_quantization;
  }
  if (model.desired_output_format.has_value() && !model.desired_output_format->empty()) {
    model_json["materialization"]["desired_output_format"] = *model.desired_output_format;
  }
  if (model.quantization.has_value() && !model.quantization->empty()) {
    model_json["materialization"]["quantization"] = *model.quantization;
  }
  if (!model.keep_source) {
    model_json["materialization"]["keep_source"] = model.keep_source;
  }
  if (model.writeback_enabled) {
    model_json["materialization"]["writeback"] = {
        {"enabled", model.writeback_enabled},
        {"if_missing", model.writeback_if_missing},
    };
    if (model.writeback_target_node_name.has_value() &&
        !model.writeback_target_node_name->empty()) {
      model_json["materialization"]["writeback"]["target_node_name"] =
          *model.writeback_target_node_name;
    }
  }
  if (model.served_model_name.has_value() && !model.served_model_name->empty()) {
    model_json["served_model_name"] = *model.served_model_name;
  }
  if (model.target_filename.has_value() && !model.target_filename->empty()) {
    model_json["target_filename"] = *model.target_filename;
  }
  if (model.sha256.has_value() && !model.sha256->empty()) {
    model_json["sha256"] = *model.sha256;
  }
  value_["model"] = std::move(model_json);
}

void DesiredStateV2Projector::ProjectInteraction() {
  if (!state_.interaction.has_value()) {
    return;
  }

  nlohmann::json interaction_json =
      StateJsonSettingsCodecs::ToJson(*state_.interaction);
  const auto instance = std::find_if(
      state_.instances.begin(), state_.instances.end(),
      [](const InstanceSpec& value) { return value.role == InstanceRole::Interaction; });
  if (instance != state_.instances.end()) {
    const auto env = ProjectorSupport::ProjectCustomEnv(*instance, true);
    if (!env.empty()) {
      interaction_json["env"] = env;
    }
  }
  if (!interaction_json.empty()) {
    value_["interaction"] = std::move(interaction_json);
  }
}

void DesiredStateV2Projector::ProjectRuntime() {
  nlohmann::json runtime = {
      {"engine", state_.inference.runtime_engine},
      {"gpu_backend", state_.inference.gpu_backend},
      {"workers", std::max(1, static_cast<int>(worker_instances_.size()))},
      {"max_model_len", state_.inference.max_model_len},
      {"llama_ctx_size", state_.inference.llama_ctx_size},
      {"max_num_seqs", state_.inference.max_num_seqs},
      {"gpu_memory_utilization", state_.inference.gpu_memory_utilization},
  };
  // llama.cpp planes are replicas and have no distributed backend.
  if (!state_.inference.distributed_backend.empty()) {
    runtime["distributed_backend"] = state_.inference.distributed_backend;
  }
  if (state_.inference.max_num_batched_tokens > 0) {
    runtime["max_num_batched_tokens"] =
        state_.inference.max_num_batched_tokens;
  }
  if (state_.inference.kv_cache_memory_bytes > 0) {
    runtime["kv_cache_memory_bytes"] = state_.inference.kv_cache_memory_bytes;
  }
  if (state_.inference.pipeline_parallel_size != 1) {
    runtime["pipeline_parallel_size"] = state_.inference.pipeline_parallel_size;
  }
  if (state_.inference.tensor_parallel_size != 1) {
    runtime["tensor_parallel_size"] = state_.inference.tensor_parallel_size;
  }
  if (state_.inference.enable_expert_parallel) {
    runtime["enable_expert_parallel"] = true;
  }
  if (state_.inference.enforce_eager) {
    runtime["enforce_eager"] = true;
  }
  if (state_.inference.dtype != "auto") {
    runtime["dtype"] = state_.inference.dtype;
  }
  if (!state_.inference.quantization.empty()) {
    runtime["quantization"] = state_.inference.quantization;
  }
  if (!state_.inference.quantization_config.empty()) {
    runtime["quantization_config"] = state_.inference.quantization_config;
  }
  if (state_.inference.kv_cache_dtype != "auto") {
    runtime["kv_cache_dtype"] = state_.inference.kv_cache_dtype;
  }
  if (state_.inference.calculate_kv_scales) {
    runtime["calculate_kv_scales"] = true;
  }
  // Managed inference needs the explicit value for both engines: a projection
  // without it renders the default (true) again.
  if (state_.inference.runtime_engine == "vllm" ||
      state_.inference.runtime_engine == "llama.cpp") {
    runtime["enable_prefix_caching"] = state_.inference.enable_prefix_caching;
  }
  if (state_.inference.runtime_engine == "vllm") {
    if (state_.inference.prefix_match_unit > 0) {
      runtime["prefix_match_unit"] = state_.inference.prefix_match_unit;
    }
  }
  if (!state_.inference.speculative_config_json.empty()) {
    runtime["speculative_config"] = nlohmann::json::parse(
        state_.inference.speculative_config_json);
  }
  if (!state_.inference.compilation_config_json.empty()) {
    runtime["compilation_config"] = nlohmann::json::parse(
        state_.inference.compilation_config_json);
  }
  if (state_.inference.tokenizer_mode != "auto") {
    runtime["tokenizer_mode"] = state_.inference.tokenizer_mode;
  }
  if (!state_.inference.reasoning_parser.empty()) {
    runtime["reasoning_parser"] = state_.inference.reasoning_parser;
  }
  if (!state_.inference.reasoning_end_text.empty()) {
    runtime["reasoning_end_text"] = state_.inference.reasoning_end_text;
  }
  if (!state_.inference.tool_call_parser.empty()) {
    runtime["tool_call_parser"] = state_.inference.tool_call_parser;
  }
  if (state_.inference.enable_auto_tool_choice) {
    runtime["enable_auto_tool_choice"] = true;
  }
  if (state_.inference.language_model_only) {
    runtime["language_model_only"] = true;
  }
  if (!state_.inference.vllm_fp8_scale_artifact.empty()) {
    runtime["vllm_fp8_scale_artifact"] = state_.inference.vllm_fp8_scale_artifact;
  }
  if (state_.inference.vllm_fp8_scale_policy != "disabled") {
    runtime["vllm_fp8_scale_policy"] = state_.inference.vllm_fp8_scale_policy;
  }
  if (!state_.inference.vllm_tuned_config_folder.empty()) {
    runtime["vllm_tuned_config_folder"] = state_.inference.vllm_tuned_config_folder;
  }
  if (state_.inference.moe_backend != "auto") {
    runtime["moe_backend"] = state_.inference.moe_backend;
  }
  if (state_.inference.attention_backend != "auto") {
    runtime["attention_backend"] = state_.inference.attention_backend;
  }
  if (state_.inference.gdn_prefill_backend != "auto") {
    runtime["gdn_prefill_backend"] = state_.inference.gdn_prefill_backend;
  }
  if (state_.inference.flashinfer_sampler != "auto") {
    runtime["flashinfer_sampler"] = state_.inference.flashinfer_sampler;
  }
  if (!state_.inference.flashinfer_autotune) {
    runtime["flashinfer_autotune"] = false;
  }
  if (state_.inference.trust_remote_code) {
    runtime["trust_remote_code"] = true;
  }
  if (!state_.inference.reasoning_parser.empty()) {
    runtime["reasoning_parser"] = state_.inference.reasoning_parser;
  }
  if (!state_.inference.reasoning_end_text.empty()) {
    runtime["reasoning_end_text"] = state_.inference.reasoning_end_text;
  }
  if (!state_.inference.tool_call_parser.empty()) {
    runtime["tool_call_parser"] = state_.inference.tool_call_parser;
  }
  if (state_.inference.enable_auto_tool_choice) {
    runtime["enable_auto_tool_choice"] = true;
  }
  if (state_.inference.language_model_only) {
    runtime["language_model_only"] = true;
  }
  if (!state_.inference.gpu_backend_by_node.empty()) {
    runtime["gpu_backend_by_node"] = state_.inference.gpu_backend_by_node;
  }
  value_["runtime"] = std::move(runtime);
}

void DesiredStateV2Projector::ProjectNetwork() {
  nlohmann::json network = {
      {"gateway_port", state_.gateway.listen_port},
      {"inference_port", state_.inference.api_port},
      {"server_name", state_.gateway.server_name},
  };
  if (state_.gateway.listen_host != "0.0.0.0") {
    network["listen_host"] = state_.gateway.listen_host;
  }
  if (state_.inference.rendezvous_port != 29500) {
    network["rendezvous_port"] = state_.inference.rendezvous_port;
  }
  value_["network"] = std::move(network);
}

// infer.image and worker.image are the images of the plane backend. A node of
// another backend runs an image of backend_images, so the image comes from an
// instance on a node of the plane backend. Without such an instance it is empty.
std::string DesiredStateV2Projector::DefaultBackendImage(InstanceRole role) const {
  for (const auto& instance : state_.instances) {
    if (instance.role == role &&
        EffectiveNodeGpuBackend(state_.inference, instance.node_name) ==
            state_.inference.gpu_backend) {
      return instance.image;
    }
  }
  return {};
}

void DesiredStateV2Projector::ProjectInfer() {
  if (infer_instance_ == nullptr) {
    return;
  }

  nlohmann::json infer = nlohmann::json::object();
  const std::string infer_image = DefaultBackendImage(InstanceRole::Infer);
  if (!infer_image.empty() && infer_image != kDefaultInferImage) {
    infer["image"] = infer_image;
  }
  if (!state_.inference.infer_backend_images.empty()) {
    infer["backend_images"] = state_.inference.infer_backend_images;
  }
  const auto start =
      ProjectorSupport::ProjectServiceStart(*infer_instance_, std::string(kDefaultInferCommand));
  if (!start.is_null()) {
    infer["start"] = start;
  }
  auto env = ProjectorSupport::ProjectCustomEnv(*infer_instance_, true);
  // Preserve an explicit gateway override when the controller reloads the plane.
  const auto port = infer_instance_->environment.find("NAIM_GATEWAY_PORT");
  if (port != infer_instance_->environment.end() && !port->second.empty() &&
      port->second != std::to_string(state_.gateway.listen_port)) {
    env[port->first] = port->second;
  }
  // The model cost mode is an operator setting, independent of the derived
  // runtime identity and token variables.
  const auto cost_mode = infer_instance_->environment.find("NAIM_INFER_MODEL_COST_MODE");
  if (cost_mode != infer_instance_->environment.end()) {
    env[cost_mode->first] = cost_mode->second;
  }
  if (!env.empty()) {
    infer["env"] = env;
  }
  const auto publish = ProjectorSupport::ProjectPublishedPorts(*infer_instance_);
  if (!publish.empty()) {
    infer["publish"] = publish;
  }
  const int replicas = InferReplicaCount();
  if (state_.plane_mode == PlaneMode::Llm && state_.inference.runtime_engine == "llama.cpp") {
    infer["replicas"] = std::max(1, replicas);
  }
  const auto storage =
      ProjectorSupport::ProjectServiceStorage(FindDiskByName(infer_instance_->private_disk_name));
  if (!storage.is_null()) {
    infer["storage"] = storage;
  }
  if (!infer.empty()) {
    value_["infer"] = std::move(infer);
  }
}

void DesiredStateV2Projector::ProjectWorker() {
  if (worker_instances_.empty()) {
    return;
  }

  nlohmann::json worker = nlohmann::json::object();
  const std::string worker_image = DefaultBackendImage(InstanceRole::Worker);
  if (!worker_image.empty() && !ProjectorSupport::IsDefaultWorkerImage(worker_image)) {
    worker["image"] = worker_image;
  }
  if (!state_.inference.worker_backend_images.empty()) {
    worker["backend_images"] = state_.inference.worker_backend_images;
  }
  const auto start =
      ProjectorSupport::ProjectServiceStart(
          *worker_instances_.front(),
          std::string(kDefaultWorkerCommand));
  if (!start.is_null()) {
    worker["start"] = start;
  }
  const auto env = ProjectorSupport::ProjectCustomEnv(*worker_instances_.front(), true);
  if (!env.empty()) {
    worker["env"] = env;
  }
  const auto publish = ProjectorSupport::ProjectPublishedPorts(*worker_instances_.front());
  if (!publish.empty()) {
    worker["publish"] = publish;
  }

  bool same_gpu = true;
  const std::optional<std::string> first_gpu = worker_instances_.front()->gpu_device;
  for (const auto* worker_instance : worker_instances_) {
    same_gpu = same_gpu && worker_instance->gpu_device == first_gpu;
  }

  const bool each_has_gpu = std::all_of(
      worker_instances_.begin(), worker_instances_.end(), [](const auto* worker_instance) {
        return worker_instance->gpu_device.has_value() && !worker_instance->gpu_device->empty();
      });
  if (same_gpu) {
    if (first_gpu.has_value() && !first_gpu->empty()) {
      worker["gpu_device"] = *first_gpu;
    }
  } else if (each_has_gpu) {
    nlohmann::json gpu_devices = nlohmann::json::array();
    for (const auto* worker_instance : worker_instances_) {
      gpu_devices.push_back(*worker_instance->gpu_device);
    }
    worker["gpu_devices"] = std::move(gpu_devices);
  }

  const auto storage =
      ProjectorSupport::ProjectServiceStorage(
          FindDiskByName(worker_instances_.front()->private_disk_name));
  if (!storage.is_null()) {
    worker["storage"] = storage;
  }

  if (!worker.empty()) {
    value_["worker"] = std::move(worker);
  }
}

void DesiredStateV2Projector::ProjectApp() {
  if (app_instances_.empty()) {
    value_["app"] = {{"enabled", false}};
    return;
  }

  nlohmann::json apps = nlohmann::json::array();
  const bool has_gpu_placement = std::any_of(
      app_instances_.begin(), app_instances_.end(), [](const auto* instance) {
        return instance != nullptr && instance->app_gpu_placement.has_value();
      });
  const bool named_apps = app_instances_.size() > 1 || has_gpu_placement;
  const auto build_app_json = [&](const InstanceSpec& instance, bool primary) {
    nlohmann::json app = {
        {"enabled", true},
        {"image", instance.image},
    };
    if (instance.memory_limit_mb.has_value()) {
      app["memory_limit_mb"] = *instance.memory_limit_mb;
    }
    if (instance.memory_swap_limit_mb.has_value()) {
      app["memory_swap_limit_mb"] = *instance.memory_swap_limit_mb;
    }
    if (named_apps || !primary) {
      app["name"] = instance.environment.contains("NAIM_APP_NAME")
                        ? instance.environment.at("NAIM_APP_NAME")
                        : instance.name;
      app["primary"] = primary;
    }
    if (instance.app_gpu_placement.has_value()) {
      const auto& request = *instance.app_gpu_placement;
      auto& placement = app["placement"];
      placement = {{"policy", "spread"},
                   {"memory_mb", request.memory_mb},
                   {"backends", request.backends}};
      if (request.node.has_value()) {
        placement["node"] = *request.node;
      }
    }
    const auto start = ProjectorSupport::ProjectServiceStart(instance, std::string{});
    if (!start.is_null()) {
      app["start"] = start;
    }
    auto env = ProjectorSupport::ProjectCustomEnv(instance, true);
    for (const auto& model_mount : instance.app_model_mounts) {
      if (!model_mount.env_var.empty()) {
        env.erase(model_mount.env_var);
      }
    }
    if (!env.empty()) {
      app["env"] = env;
    }
    if (!instance.app_model_mounts.empty()) {
      nlohmann::json models = nlohmann::json::array();
      for (const auto& model_mount : instance.app_model_mounts) {
        nlohmann::json source = {
            {"type", "library"},
            {"path", model_mount.source_path},
        };
        if (!model_mount.source_node_name.empty()) {
          source["node"] = model_mount.source_node_name;
        }
        if (!model_mount.source_paths.empty() &&
            !(model_mount.source_paths.size() == 1 &&
              model_mount.source_paths.front() == model_mount.source_path)) {
          source["paths"] = model_mount.source_paths;
        }
        nlohmann::json model = {
            {"name", model_mount.name},
            {"source", source},
            {"mount_path", model_mount.mount_path},
            {"required", model_mount.required},
        };
        if (!model_mount.env_var.empty()) {
          model["env"] = model_mount.env_var;
        }
        models.push_back(std::move(model));
      }
      app["models"] = std::move(models);
    }
    const auto publish = ProjectorSupport::ProjectPublishedPorts(instance);
    if (!publish.empty()) {
      app["publish"] = publish;
    }
    const auto storage =
        ProjectorSupport::ProjectServiceStorage(FindDiskByName(instance.private_disk_name));
    if (!storage.is_null()) {
      app["storage"] = storage;
    }
    return app;
  };

  const InstanceSpec* primary_app = nullptr;
  for (const auto* instance : app_instances_) {
    if (instance == nullptr) {
      continue;
    }
    const auto it = instance->environment.find("NAIM_APP_PRIMARY");
    if (it != instance->environment.end() && it->second == "true") {
      primary_app = instance;
      break;
    }
  }
  if (primary_app == nullptr && !has_gpu_placement) {
    primary_app = app_instances_.front();
  }

  for (const auto* instance : app_instances_) {
    if (instance == nullptr) {
      continue;
    }
    apps.push_back(build_app_json(*instance, instance == primary_app));
  }

  if (!named_apps) {
    value_["app"] = apps.front();
    return;
  }
  value_["apps"] = std::move(apps);
}

void DesiredStateV2Projector::ProjectSkills() {
  if (!state_.skills.has_value() && skills_instance_ == nullptr) {
    return;
  }

  if (skills_instance_ == nullptr) {
    value_["skills"] = {{"enabled", false}};
    return;
  }

  nlohmann::json skills = {
      {"enabled", state_.skills.value_or(SkillsSettings{}).enabled},
  };
  if (state_.skills.has_value() && !state_.skills->factory_skill_ids.empty()) {
    skills["factory_skill_ids"] = state_.skills->factory_skill_ids;
  }
  if (state_.skills.has_value()) {
    // The state JSON codec writes the same programs object.
    const auto settings = StateJsonSettingsCodecs::ToJson(*state_.skills);
    if (settings.contains("programs")) skills["programs"] = settings.at("programs");
  }
  if (skills_instance_->image != kDefaultSkillsImage) {
    skills["image"] = skills_instance_->image;
  }
  const auto start =
      ProjectorSupport::ProjectServiceStart(
          *skills_instance_,
          std::string(kDefaultSkillsCommand));
  if (!start.is_null()) {
    skills["start"] = start;
  }
  const auto env = ProjectorSupport::ProjectCustomEnv(*skills_instance_, true);
  if (!env.empty()) {
    skills["env"] = env;
  }
  const auto publish = ProjectorSupport::ProjectPublishedPorts(*skills_instance_);
  if (!publish.empty()) {
    skills["publish"] = publish;
  }
  const auto storage =
      ProjectorSupport::ProjectServiceStorage(
          FindDiskByName(skills_instance_->private_disk_name));
  if (!storage.is_null()) {
    skills["storage"] = storage;
  }
  value_["skills"] = std::move(skills);
}

void DesiredStateV2Projector::ProjectBrowsing() {
  if (!state_.browsing.has_value() && browsing_instance_ == nullptr) {
    return;
  }

  if (browsing_instance_ == nullptr) {
    value_["webgateway"] = {{"enabled", false}};
    return;
  }

  nlohmann::json browsing = {
      {"enabled", state_.browsing.value_or(BrowsingSettings{}).enabled},
  };
  if (state_.browsing.has_value() && state_.browsing->policy.has_value()) {
    const auto& policy = *state_.browsing->policy;
    nlohmann::json policy_json = {
        {"browser_session_enabled", policy.browser_session_enabled},
        {"rendered_browser_enabled", policy.rendered_browser_enabled},
        {"login_enabled", policy.login_enabled},
        {"max_search_results", policy.max_search_results},
        {"max_fetch_bytes", policy.max_fetch_bytes},
        {"max_browser_sessions", policy.max_browser_sessions},
        {"browser_session_idle_timeout_seconds",
         policy.browser_session_idle_timeout_seconds},
    };
    if (!policy.cef_enabled) {
      policy_json["cef_enabled"] = policy.cef_enabled;
    }
    if (!policy.allowed_domains.empty()) {
      policy_json["allowed_domains"] = policy.allowed_domains;
    }
    if (!policy.blocked_domains.empty()) {
      policy_json["blocked_domains"] = policy.blocked_domains;
    }
    if (!policy.blocked_targets.empty()) {
      policy_json["blocked_targets"] = policy.blocked_targets;
    }
    if (!policy.response_review_enabled) {
      policy_json["response_review_enabled"] = policy.response_review_enabled;
    }
    if (policy.policy_version != "webgateway-v1") {
      policy_json["policy_version"] = policy.policy_version;
    }
    browsing["policy"] = std::move(policy_json);
  }
  if (state_.browsing.has_value() &&
      (state_.browsing->outbound_broker.enabled ||
       state_.browsing->outbound_broker.image != OutboundBrokerSettings::kDefaultImage)) {
    browsing["outbound_broker"] = StateJsonSettingsCodecs::ToJson(state_.browsing->outbound_broker);
  }
  if (browsing_instance_->image != kDefaultWebGatewayImage) {
    browsing["image"] = browsing_instance_->image;
  }
  const auto start =
      ProjectorSupport::ProjectServiceStart(
          *browsing_instance_,
          std::string(kDefaultWebGatewayCommand));
  if (!start.is_null()) {
    browsing["start"] = start;
  }
  const auto env = ProjectorSupport::ProjectCustomEnv(*browsing_instance_, true);
  if (!env.empty()) {
    browsing["env"] = env;
  }
  const auto publish = ProjectorSupport::ProjectPublishedPorts(*browsing_instance_);
  if (!publish.empty()) {
    browsing["publish"] = publish;
  }
  const auto storage =
      ProjectorSupport::ProjectServiceStorage(
          FindDiskByName(browsing_instance_->private_disk_name));
  if (!storage.is_null()) {
    browsing["storage"] = storage;
  }
  value_["webgateway"] = std::move(browsing);
}

void DesiredStateV2Projector::ProjectVoiceListener() {
  if (!state_.voice_listener.has_value() || voice_module_instance_ == nullptr) {
    return;
  }
  if (!value_.contains("features") || !value_.at("features").is_object()) {
    return;
  }
  auto& voice_json = value_["features"]["voice_listener"];
  const auto start = ProjectorSupport::ProjectServiceStart(
      *voice_module_instance_,
      std::string(ProjectorSupport::kDefaultVoiceModuleCommand));
  if (!start.is_null()) {
    voice_json["start"] = start;
  }
  auto env = ProjectorSupport::ProjectCustomEnv(*voice_module_instance_, true);
  env.erase("WHISPER_MODEL_PATH");
  if (!env.empty()) {
    voice_json["env"] = env;
  }
  const auto publish = ProjectorSupport::ProjectPublishedPorts(*voice_module_instance_);
  if (!publish.empty()) {
    voice_json["publish"] = publish;
  }
  const auto storage = ProjectorSupport::ProjectServiceStorage(
      FindDiskByName(voice_module_instance_->private_disk_name));
  if (!storage.is_null()) {
    voice_json["storage"] = storage;
  }
}

void DesiredStateV2Projector::ProjectVoiceMaker() {
  if (!state_.voice_maker.has_value() || voice_maker_instance_ == nullptr) {
    return;
  }
  if (!value_.contains("features") || !value_.at("features").is_object()) {
    return;
  }
  auto& voice_json = value_["features"]["voice_maker"];
  const auto start = ProjectorSupport::ProjectServiceStart(
      *voice_maker_instance_,
      std::string(ProjectorSupport::kDefaultVoiceMakerCommand));
  if (!start.is_null()) {
    voice_json["start"] = start;
  }
  auto env = ProjectorSupport::ProjectCustomEnv(*voice_maker_instance_, true);
  // Keys of the removed OmniVoice engine are dropped from saved plane states.
  std::erase_if(env, [](const auto& item) { return item.first.starts_with("OMNIVOICE_"); });
  env.erase("QWEN3_TTS_MODEL_PATH");
  env.erase("NAIM_VOICE_MAKER_PREWARM");
  env.erase("NAIM_VOICE_MAKER_PREWARM_PROFILE");
  env.erase("NAIM_VOICE_MAKER_ENGINE");
  env.erase("NAIM_VOICE_MAKER_LANGUAGE");
  env.erase("NAIM_VOICE_MAKER_OUTPUT_FORMAT");
  env.erase("QWEN3_TTS_VOICE_PROFILE");
  env.erase("QWEN3_TTS_CUSTOM_VOICE_DIR");
  env.erase("SPEAKER_SAMPLES_DIR");
  env.erase("QWEN3_TTS_SUPPORTED_LANGUAGES");
  env.erase("QWEN3_TTS_CODEC_CHUNK_FRAMES");
  env.erase("QWEN3_TTS_INITIAL_CODEC_CHUNK_FRAMES");
  env.erase("QWEN3_TTS_CODEC_CHUNK_RAMP");
  env.erase("QWEN3_TTS_CODEC_LEFT_CONTEXT_FRAMES");
  env.erase("QWEN3_TTS_ACTIVE_STREAM_WINDOW");
  env.erase("QWEN3_TTS_MAX_NUM_SEQS");
  env.erase("QWEN3_TTS_STAGE_KV_CACHE_MEMORY_MB");
  if (!env.empty()) {
    voice_json["env"] = env;
  }
  const auto publish = ProjectorSupport::ProjectPublishedPorts(*voice_maker_instance_);
  if (!publish.empty()) {
    voice_json["publish"] = publish;
  }
  const auto storage = ProjectorSupport::ProjectServiceStorage(
      FindDiskByName(voice_maker_instance_->private_disk_name));
  if (!storage.is_null()) {
    voice_json["storage"] = storage;
  }
}

void DesiredStateV2Projector::ProjectResources() {
  nlohmann::json resources = nlohmann::json::object();
  if (!worker_instances_.empty()) {
    const auto* worker = worker_instances_.front();
    resources["worker"] = {
        {"placement_mode", ToString(worker->placement_mode)},
        {"share_mode", ToString(worker->share_mode)},
        {"gpu_fraction", worker->gpu_fraction},
    };
    if (worker->memory_cap_mb.has_value()) {
      resources["worker"]["memory_cap_mb"] = *worker->memory_cap_mb;
    }
  }
  if (voice_module_instance_ != nullptr && voice_module_instance_->gpu_device.has_value()) {
    resources["voice_module"] = {
        {"gpu_enabled", true},
        {"share_mode", ToString(voice_module_instance_->share_mode)},
        {"gpu_fraction", voice_module_instance_->gpu_fraction},
    };
    if (voice_module_instance_->priority != kDefaultVoiceModuleGpuPriority) {
      resources["voice_module"]["priority"] = voice_module_instance_->priority;
    }
    if (voice_module_instance_->preemptible) {
      resources["voice_module"]["preemptible"] = true;
    }
    if (voice_module_instance_->memory_cap_mb.has_value()) {
      resources["voice_module"]["memory_cap_mb"] = *voice_module_instance_->memory_cap_mb;
    }
    if (std::abs(voice_module_instance_->gpu_fraction - kDefaultVoiceModuleGpuFraction) < 1e-9 &&
        voice_module_instance_->share_mode == GpuShareMode::Shared &&
        voice_module_instance_->priority == kDefaultVoiceModuleGpuPriority &&
        !voice_module_instance_->preemptible &&
        !voice_module_instance_->memory_cap_mb.has_value()) {
      resources["voice_module"] = {{"gpu_enabled", true}};
    }
  }
  if (voice_maker_instance_ != nullptr && voice_maker_instance_->gpu_device.has_value()) {
    resources["voice_maker"] = {
        {"gpu_enabled", true},
        {"share_mode", ToString(voice_maker_instance_->share_mode)},
        {"gpu_fraction", voice_maker_instance_->gpu_fraction},
    };
    if (voice_maker_instance_->priority != kDefaultVoiceMakerGpuPriority) {
      resources["voice_maker"]["priority"] = voice_maker_instance_->priority;
    }
    if (voice_maker_instance_->preemptible) {
      resources["voice_maker"]["preemptible"] = true;
    }
    if (voice_maker_instance_->memory_cap_mb.has_value()) {
      resources["voice_maker"]["memory_cap_mb"] = *voice_maker_instance_->memory_cap_mb;
    }
    if (std::abs(voice_maker_instance_->gpu_fraction - kDefaultVoiceMakerGpuFraction) < 1e-9 &&
        voice_maker_instance_->share_mode == GpuShareMode::Shared &&
        voice_maker_instance_->priority == kDefaultVoiceMakerGpuPriority &&
        !voice_maker_instance_->preemptible &&
        !voice_maker_instance_->memory_cap_mb.has_value()) {
      resources["voice_maker"] = {{"gpu_enabled", true}};
    }
  }
  if (shared_disk_ != nullptr) {
    resources["shared_disk_gb"] = shared_disk_->size_gb;
  } else {
    resources["shared_disk_gb"] = kDefaultSharedDiskSizeGb;
  }
  if (!resources.empty()) {
    value_["resources"] = std::move(resources);
  }
}

std::string DesiredStateV2Projector::DefaultNodeName() const {
  return DesiredStatePlacementResolver(state_).DefaultNodeName();
}

int DesiredStateV2Projector::InferReplicaCount() const {
  std::set<std::string> infer_instance_names;
  for (const auto* worker_instance : worker_instances_) {
    const auto it = worker_instance->environment.find("NAIM_INFER_INSTANCE_NAME");
    if (it == worker_instance->environment.end() || it->second.empty()) {
      continue;
    }
    infer_instance_names.insert(it->second);
  }
  return static_cast<int>(infer_instance_names.size());
}

const InstanceSpec* DesiredStateV2Projector::FindInstance(InstanceRole role) const {
  for (const auto& instance : state_.instances) {
    if (instance.role == role) {
      return &instance;
    }
  }
  return nullptr;
}

std::vector<const InstanceSpec*> DesiredStateV2Projector::FindInstances(InstanceRole role) const {
  std::vector<const InstanceSpec*> instances;
  for (const auto& instance : state_.instances) {
    if (instance.role == role) {
      instances.push_back(&instance);
    }
  }
  return instances;
}

std::vector<const InstanceSpec*> DesiredStateV2Projector::FindWorkerInstances() const {
  std::vector<const InstanceSpec*> instances;
  for (const auto& instance : state_.instances) {
    if (instance.role == InstanceRole::Worker) {
      instances.push_back(&instance);
    }
  }
  return instances;
}

const DiskSpec* DesiredStateV2Projector::FindDiskByName(const std::string& name) const {
  for (const auto& disk : state_.disks) {
    if (disk.name == name) {
      return &disk;
    }
  }
  return nullptr;
}

const DiskSpec* DesiredStateV2Projector::FindSharedDisk() const {
  if (!state_.plane_shared_disk_name.empty()) {
    return FindDiskByName(state_.plane_shared_disk_name);
  }
  for (const auto& disk : state_.disks) {
    if (disk.kind == DiskKind::PlaneShared) {
      return &disk;
    }
  }
  return nullptr;
}

nlohmann::json DesiredStateV2Projector::ProjectModelSource() const {
  const auto& model = *state_.bootstrap_model;
  nlohmann::json source = nlohmann::json::object();
  const std::string source_type = PreferredModelSourceType();
  source["type"] = source_type;
  if (!model.model_id.empty()) {
    source["ref"] = model.model_id;
  }
  if (source_type == "local" && model.local_path.has_value() && !model.local_path->empty()) {
    source["path"] = *model.local_path;
  }
  if (source_type == "url") {
    if (model.source_url.has_value() && !model.source_url->empty()) {
      source["url"] = *model.source_url;
    }
    if (!model.source_urls.empty()) {
      source["urls"] = model.source_urls;
    }
  }
  return source;
}

std::string DesiredStateV2Projector::PreferredModelSourceType() const {
  const auto& model = *state_.bootstrap_model;
  if (model.source_url.has_value() || !model.source_urls.empty()) {
    return "url";
  }
  if (model.local_path.has_value() && model.materialization_mode == "reference") {
    return "local";
  }
  if (model.materialization_mode == "prepare_on_worker") {
    return "library";
  }
  return "huggingface";
}

std::string DesiredStateV2Projector::AddBundlePrefixIfRelative(const std::string& value) const {
  if (value.empty() || value.front() == '/' || value.rfind("bundle://", 0) == 0) {
    return value;
  }
  return "bundle://" + value;
}

}  // namespace naim
