#pragma once

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "naim/state/container_logging_config.h"

namespace naim {

enum class InstanceRole {
  Infer,
  Worker,
  App,
  Skills,
  Browsing,
  Interaction,
  VoiceModule,
  VoiceMaker,
  SkillRunner,
  Office,
};

enum class DiskKind {
  PlaneShared,
  InferPrivate,
  WorkerPrivate,
  AppPrivate,
  SkillsPrivate,
  BrowsingPrivate,
  InteractionPrivate,
  VoiceModulePrivate,
  VoiceMakerPrivate,
  OfficePrivate,
};

inline bool IsPrivateDiskKind(DiskKind kind) {
  return kind == DiskKind::InferPrivate ||
         kind == DiskKind::WorkerPrivate ||
         kind == DiskKind::AppPrivate ||
         kind == DiskKind::SkillsPrivate ||
         kind == DiskKind::BrowsingPrivate ||
         kind == DiskKind::InteractionPrivate ||
         kind == DiskKind::VoiceModulePrivate ||
         kind == DiskKind::VoiceMakerPrivate ||
         kind == DiskKind::OfficePrivate;
}

inline bool IsNodeLocalDiskKind(DiskKind kind) {
  return IsPrivateDiskKind(kind);
}

inline bool InstanceNeedsSharedDiskMount(InstanceRole role) {
  return role == InstanceRole::Infer ||
         role == InstanceRole::Worker ||
         role == InstanceRole::App ||
         role == InstanceRole::Skills ||
         role == InstanceRole::Browsing ||
         role == InstanceRole::Interaction ||
         role == InstanceRole::VoiceModule ||
         role == InstanceRole::VoiceMaker;
}

inline bool InstanceNeedsPrivateDisk(InstanceRole role) {
  return role == InstanceRole::Worker ||
         role == InstanceRole::App ||
         role == InstanceRole::Skills ||
         role == InstanceRole::Browsing ||
         role == InstanceRole::Interaction ||
         role == InstanceRole::VoiceModule ||
         role == InstanceRole::VoiceMaker ||
         role == InstanceRole::Office;
}

struct PublishedPort {
  std::string host_ip = "127.0.0.1";
  int host_port = 0;
  int container_port = 0;
};

// A TCP channel from the gateway infer to a llama.cpp replica on another node.
// The model containers have no network outside their node. On the gateway
// node, a link-out service has the name of the replica and sends the stream to
// the link address of the replica node. There, a link-in service checks the
// plane link key and sends the stream to the replica.
struct PlaneLinkSpec {
  std::string name;        // The replica infer instance.
  std::string from_node;   // The node of the gateway infer.
  std::string to_node;     // The node of the replica.
  int port = 0;            // The gateway port of the replica.
  // The link address of to_node (its address on the private network of the
  // hosts). The controller sets it only in host assignments.
  std::string to_address;
  // The plane link key (HMAC of the plane runtime token). The controller sets
  // it only in host assignments; the stored and reported states never hold it.
  std::string key;
};

enum class GpuShareMode {
  Exclusive,
  Shared,
  BestEffort,
};

enum class PlacementMode {
  Manual,
  Auto,
  Movable,
};

enum class PlaneMode {
  Compute,
  Llm,
};

enum class HostExecutionMode {
  InferOnly,
  WorkerOnly,
  Mixed,
};

// Whether a host in the given execution mode may run instances of the given
// role. Mixed hosts accept every role. THE single source of this rule: the
// desired-state policy service and the node-selection capability filter both
// read it.
inline bool NodeAllowsInstanceRole(HostExecutionMode execution_mode, InstanceRole role) {
  switch (execution_mode) {
    case HostExecutionMode::InferOnly:
      return role == InstanceRole::Infer || role == InstanceRole::App ||
             role == InstanceRole::Skills || role == InstanceRole::SkillRunner ||
             role == InstanceRole::Interaction || role == InstanceRole::Office;
    case HostExecutionMode::WorkerOnly:
      return role == InstanceRole::Worker;
    case HostExecutionMode::Mixed:
      return true;
  }
  return true;
}

struct DiskSpec {
  std::string name;
  DiskKind kind = DiskKind::PlaneShared;
  std::string plane_name;
  std::string owner_name;
  std::string node_name;
  std::string host_path;
  std::string container_path;
  int size_gb = 0;
  // The controller assigns this ID once per plane. Empty selects a pre-migration image.
  std::string storage_namespace = {};
};

struct AppModelMountSpec {
  std::string name;
  std::string source_path;
  std::string source_node_name;
  std::vector<std::string> source_paths;
  std::string host_path;
  std::string mount_path;
  std::string env_var;
  bool required = true;
};

struct AppGpuPlacement {
  int memory_mb = 0;
  std::vector<std::string> backends;
  std::optional<std::string> node;
  std::string fallback_node;
};

struct InstanceSpec {
  std::string name;
  InstanceRole role = InstanceRole::Infer;
  std::string plane_name;
  std::string node_name;
  std::string image;
  std::string command;
  std::string private_disk_name;
  std::string shared_disk_name;
  std::vector<std::string> depends_on;
  std::map<std::string, std::string> environment;
  std::map<std::string, std::string> labels;
  std::vector<PublishedPort> published_ports;
  std::optional<std::string> gpu_device;
  PlacementMode placement_mode = PlacementMode::Manual;
  GpuShareMode share_mode = GpuShareMode::Exclusive;
  double gpu_fraction = 0.0;
  int priority = 100;
  bool preemptible = false;
  std::optional<int> memory_cap_mb;
  std::optional<int> memory_limit_mb;
  std::optional<int> memory_swap_limit_mb;
  int private_disk_size_gb = 0;
  std::vector<AppModelMountSpec> app_model_mounts;
  std::optional<AppGpuPlacement> app_gpu_placement;
};

struct NodeInventory {
  std::string name;
  std::string platform;
  HostExecutionMode execution_mode = HostExecutionMode::Mixed;
  std::vector<std::string> gpu_devices;
  std::map<std::string, int> gpu_memory_mb;
};

inline std::vector<std::string> EffectiveNodeGpuDevices(const NodeInventory& node) {
  std::vector<std::string> devices;
  devices.reserve(node.gpu_memory_mb.size() + node.gpu_devices.size());

  for (const auto& [gpu_device, _] : node.gpu_memory_mb) {
    devices.push_back(gpu_device);
  }
  for (const auto& gpu_device : node.gpu_devices) {
    if (std::find(devices.begin(), devices.end(), gpu_device) == devices.end()) {
      devices.push_back(gpu_device);
    }
  }

  std::sort(devices.begin(), devices.end());
  return devices;
}

inline bool NodeHasConfiguredGpuDevices(const NodeInventory& node) {
  return !EffectiveNodeGpuDevices(node).empty();
}

struct RuntimeGpuNode {
  std::string name;
  std::string node_name;
  std::string gpu_device;
  PlacementMode placement_mode = PlacementMode::Manual;
  GpuShareMode share_mode = GpuShareMode::Exclusive;
  double gpu_fraction = 0.0;
  int priority = 100;
  bool preemptible = false;
  std::optional<int> memory_cap_mb;
  bool enabled = true;
};

struct InferenceRuntimeSettings {
  std::string primary_infer_node;
  std::string runtime_engine = "llama.cpp";
  std::string data_parallel_mode = "off";
  std::string data_parallel_lb_mode = "external";
  int api_server_count = 0;
  std::string worker_group_id;
  // vLLM: mp, ray or local. llama.cpp planes are replicas and leave it empty.
  std::string distributed_backend;
  std::string worker_selection_policy = "prefer-free-then-share";
  std::string net_if = "eth0";
  std::string models_root = "/naim/shared/models";
  std::string model_cache_dir = "/naim/shared/models/cache";
  std::string runtime_log_dir = "/naim/shared/logs/infer";
  int api_port = 8000;
  int max_model_len = 8192;
  int tensor_parallel_size = 1;
  int pipeline_parallel_size = 1;
  bool enable_expert_parallel = false;
  int max_num_seqs = 16;
  int max_num_batched_tokens = 0;
  double gpu_memory_utilization = 0.9;
  long long kv_cache_memory_bytes = 0;
  bool enforce_eager = false;
  std::string dtype = "auto";
  std::string tokenizer_mode = "auto";
  std::string quantization;
  std::string quantization_config;
  std::string kv_cache_dtype = "auto";
  bool calculate_kv_scales = false;
  bool enable_prefix_caching = true;
  int prefix_match_unit = 0;
  std::string speculative_config_json;
  std::string compilation_config_json;
  std::string reasoning_parser;
  // Text that vLLM writes when a reasoning budget ends the reasoning, before
  // the end marker of the parser. Empty: only the end marker.
  std::string reasoning_end_text;
  std::string tool_call_parser;
  bool enable_auto_tool_choice = false;
  bool language_model_only = false;
  std::string vllm_fp8_scale_artifact;
  std::string vllm_fp8_scale_policy = "disabled";
  std::string vllm_tuned_config_folder;
  std::string moe_backend = "auto";
  std::string attention_backend = "auto";
  std::string gdn_prefill_backend = "auto";
  std::string flashinfer_sampler = "auto";
  bool flashinfer_autotune = true;
  bool trust_remote_code = false;
  std::string gguf_cache_dir = "/naim/shared/models/gguf";
  std::string infer_log_dir = "/naim/shared/logs/infer";
  int llama_port = 8000;
  int llama_ctx_size = 8192;
  // Zero uses the thread default for the selected backend.
  int llama_threads = 0;
  int llama_gpu_layers = 99;
  int inference_healthcheck_retries = 300;
  int inference_healthcheck_interval_sec = 5;
  int rendezvous_port = 29500;
  std::string gpu_backend = "cuda";
  // Nodes that run another GPU backend than gpu_backend (desired-state v2
  // runtime.gpu_backend_by_node). A plane can mix CUDA, ROCm and Vulkan nodes.
  std::map<std::string, std::string> gpu_backend_by_node;
  // Infer and worker images of the backends in gpu_backend_by_node (v2
  // infer.backend_images and worker.backend_images). Each backend has its own
  // artifact set.
  std::map<std::string, std::string> infer_backend_images;
  std::map<std::string, std::string> worker_backend_images;
};

inline const std::string& EffectiveNodeGpuBackend(
    const InferenceRuntimeSettings& inference,
    const std::string& node_name) {
  const auto it = inference.gpu_backend_by_node.find(node_name);
  return it == inference.gpu_backend_by_node.end() ? inference.gpu_backend : it->second;
}

// The image of a node: default_image on a node of the plane backend, else the
// image of the node backend.
inline std::string NodeBackendImage(
    const InferenceRuntimeSettings& inference,
    const std::map<std::string, std::string>& backend_images,
    const std::string& node_name,
    const std::string& default_image) {
  const auto& backend = EffectiveNodeGpuBackend(inference, node_name);
  if (backend == inference.gpu_backend) {
    return default_image;
  }
  const auto it = backend_images.find(backend);
  return it == backend_images.end() ? default_image : it->second;
}

struct WorkerGroupMemberSpec {
  std::string name;
  std::string infer_instance_name;
  std::string node_name;
  std::string gpu_device;
  int rank = 0;
  std::string replica_group_id;
  int replica_index = 0;
  int replica_size = 1;
  bool replica_leader = false;
  int data_parallel_rank = 0;
  int data_parallel_size = 1;
  int data_parallel_size_local = 1;
  int data_parallel_start_rank = 0;
  bool data_parallel_api_endpoint = false;
  std::string data_parallel_head_address;
  int data_parallel_rpc_port = 0;
  double gpu_fraction = 0.0;
  GpuShareMode share_mode = GpuShareMode::Exclusive;
  int priority = 100;
  bool preemptible = false;
  std::optional<int> memory_cap_mb;
  bool enabled = true;
  bool leader = false;
};

struct WorkerGroupSpec {
  std::string group_id;
  std::string infer_instance_name;
  std::string distributed_backend;
  std::string rendezvous_host;
  int rendezvous_port = 29500;
  int expected_workers = 0;
  std::string worker_selection_policy = "prefer-free-then-share";
  std::vector<WorkerGroupMemberSpec> members;
};

struct GatewaySettings {
  std::string listen_host = "0.0.0.0";
  int listen_port = 80;
  std::string server_name = "_";
};

struct BootstrapModelSpec {
  std::string model_id;
  std::optional<std::string> served_model_name;
  std::string materialization_mode = "copy";
  std::optional<std::string> local_path;
  std::optional<std::string> source_node_name;
  std::vector<std::string> source_paths;
  std::optional<std::string> source_format;
  std::optional<std::string> source_quantization;
  std::optional<std::string> desired_output_format;
  std::optional<std::string> quantization;
  bool keep_source = true;
  bool writeback_enabled = false;
  bool writeback_if_missing = true;
  std::optional<std::string> writeback_target_node_name;
  std::optional<std::string> source_url;
  std::vector<std::string> source_urls;
  std::optional<std::string> target_filename;
  std::optional<std::string> sha256;
};

struct InteractionSettings {
  std::map<std::string, InteractionSettings> profiles;
  // Profiles only: the name of the plane model that serves the profile. Empty
  // or "primary" selects the primary model of the plane; another name selects
  // an entry of the desired-state v2 `models` list.
  std::string model;
  int max_prompt_tokens = 0;
  std::optional<int> knowledge_context_token_budget;
  // Reasoning token budgets of the request modes instant and standard (vLLM
  // thinking_token_budget). The mode high has no budget. They apply to a
  // model that reasons in every turn (Inkling 2 also reasons at
  // reasoning_effort none) and to a Qwen 3 plane with thinking on.
  struct ReasoningBudgets {
    int instant = 128;
    int standard = 192;
  };
  std::optional<ReasoningBudgets> reasoning;
  struct CompletionPolicy {
    std::string response_mode = "normal";
    int max_tokens = 512;
    std::optional<int> target_completion_tokens;
    int max_continuations = 3;
    int max_total_completion_tokens = 1536;
    int max_elapsed_time_ms = 180000;
    std::optional<std::string> semantic_goal;
  };

  std::optional<std::string> image;
  std::optional<std::string> system_prompt;
  std::optional<std::string> analysis_system_prompt;
  bool thinking_enabled = false;
  bool intermediate_output_enabled = false;
  bool response_streaming_enabled = true;
  bool action_explanations_enabled = false;
  bool reasoning_summaries_enabled = false;
  // Diagnostic trace: a request with include_reasoning=true gets the model
  // reasoning text as choices[0].message.reasoning_content. Default protocol
  // only; the text is bounded and the controller does not store it.
  bool reasoning_trace = false;
  std::string response_protocol = "default";
  std::string response_skill_id;
  std::optional<double> default_temperature;
  std::optional<double> default_top_p;
  std::string default_response_language = "en";
  std::vector<std::string> supported_response_languages;
  bool follow_user_language = true;
  std::optional<CompletionPolicy> completion_policy;
  std::optional<CompletionPolicy> long_completion_policy;
  std::optional<CompletionPolicy> analysis_completion_policy;
  std::optional<CompletionPolicy> analysis_long_completion_policy;
  // interaction.dispatch: the controller admits at most active_generations
  // model generations of the plane at the same time. Omit dispatch for
  // automatic priority and capacity. Explicit off bypasses admission.
  struct Dispatch {
    std::string mode = "off";
    int active_generations = 1;
  };
  std::optional<Dispatch> dispatch;
};

struct SkillsSettings {
  static constexpr const char* kDefaultProgramRunnerImage = "naim/skill-runner:dev";

  bool enabled = false;
  std::vector<std::string> factory_skill_ids;
  // skills.programs.enabled: the plane runs program skills in its
  // skill-runner service.
  bool programs_enabled = false;
  // skills.programs.runner_image: the image of the skill-runner service. The
  // release refresh pins it to the release image.
  std::string program_runner_image = kDefaultProgramRunnerImage;
  // skills.programs.model_authoring: the model may create program skills in
  // this plane. A model-created skill gets the plane binding effects that it
  // declares and that allowed_effects contains.
  bool model_authoring_enabled = true;
  std::vector<std::string> model_authoring_allowed_effects{"device", "read"};
  // The completion tokens of one model call of a background creation job:
  // a whole package (code, tests, usage, schemas) is one call. A response
  // whose answer budget is smaller only starts background jobs.
  int model_authoring_max_call_tokens = 8192;
  // skills.programs.services: read-only HTTP services of the plane for the
  // ctx operation service.get. The bearer token of a service is the
  // controller setting plane_service_token:<plane>:<name>.
  struct ProgramService {
    std::string name;
    std::string url;
  };
  std::vector<ProgramService> program_services;
};

struct BrowsingPolicySettings {
  bool cef_enabled = true;
  bool browser_session_enabled = false;
  bool rendered_browser_enabled = true;
  bool login_enabled = false;
  std::vector<std::string> allowed_domains;
  std::vector<std::string> blocked_domains;
  std::vector<std::string> blocked_targets;
  bool response_review_enabled = true;
  std::string policy_version = "webgateway-v1";
  int max_search_results = 8;
  int max_fetch_bytes = 262144;
  int max_browser_sessions = 16;
  int browser_session_idle_timeout_seconds = 900;
};

// webgateway.outbound_broker: the plane runs the outbound broker
// (runtime/egress) next to the webgateway. The webgateway sends each public
// read with its signed device release to http://outbound-broker:18160. Before
// this is enabled, the operator pins the issuers and makes the state folder
// with scripts/configure-outbound-issuer.py.
struct OutboundBrokerSettings {
  static constexpr const char* kDefaultImage = "naim/outbound-broker:dev";

  bool enabled = false;
  std::string image = kDefaultImage;
};

struct BrowsingSettings {
  bool enabled = false;
  std::optional<BrowsingPolicySettings> policy;
  OutboundBrokerSettings outbound_broker;
};

struct KnowledgeContextPolicySettings {
  bool include_graph = true;
  int max_graph_depth = 1;
  int token_budget = 12000;
};

struct KnowledgeSettings {
  bool enabled = false;
  std::string service_id = "kv_default";
  std::string selection_mode = "latest";
  std::vector<std::string> selected_knowledge_ids;
  KnowledgeContextPolicySettings context_policy;
};

struct ContextCompressionFeatureSpec {
  bool enabled = false;
  std::string mode = "auto";
  std::string target = "dialog_and_knowledge";
  std::string memory_priority = "balanced";
};

struct ToolDisclosureFeatureSpec {
  bool enabled = false;
  int minimum_schema_bytes = 12288;
};

struct VoiceListenerFeatureSpec {
  bool enabled = false;
  std::string wake_phrase = "Hey Naim";
  std::string language = "auto";
  AppModelMountSpec model;
  std::optional<std::string> image;
};

struct VoiceMakerFeatureSpec {
  bool enabled = false;
  bool prewarm = true;
  std::string prewarm_profile = "representative";
  std::string engine = "qwen3-tts-vllm-omni";
  std::string language = "ru";
  std::string voice_profile = "female-neutral-v1";
  std::vector<std::string> supported_languages = {"ru", "en", "de"};
  int codec_chunk_frames = 8;
  int initial_codec_chunk_frames = 1;
  std::vector<int> codec_chunk_ramp = {1, 2, 4, 8};
  int codec_left_context_frames = 72;
  int active_stream_window = 2;
  int max_num_seqs = 4;
  std::map<std::string, int> stage_kv_cache_memory_mb;
  std::string output_format = "pcm_s16le";
  AppModelMountSpec model;
  std::optional<std::string> image;
};

struct SecuredConnectionFeatureSpec {
  bool enabled = false;
  std::vector<std::string> user_ids;
};

using WebGatewayPolicySettings = BrowsingPolicySettings;
using WebGatewaySettings = BrowsingSettings;

struct ExternalAppHostConfig {
  std::string address;
  std::optional<std::string> ssh_key_path;
  std::optional<std::string> username;
  std::optional<std::string> password;
};

struct DesiredState {
  std::string plane_name;
  std::string plane_shared_disk_name;
  std::string control_root;
  PlaneMode plane_mode = PlaneMode::Compute;
  bool protected_plane = false;
  // The campus district of the plane (a project, product or tenant). Empty
  // means that the plane has no district.
  std::string district;
  // Multi-model planes. A parent plane keeps the desired-state v2 `models`
  // list as JSON text; the controller realizes each entry as a member plane
  // named `<parent>--<model>`. A member plane names its parent.
  std::string model_members_json;
  std::string parent_plane;
  // The desired-state v2 `office` section as JSON text. The office service
  // reads it; the projection returns it unchanged.
  std::string office_json;
  std::optional<std::string> post_deploy_script;
  std::optional<std::string> placement_target;
  std::optional<BootstrapModelSpec> bootstrap_model;
  std::optional<InteractionSettings> interaction;
  std::optional<SkillsSettings> skills;
  std::optional<BrowsingSettings> browsing;
  std::optional<KnowledgeSettings> knowledge;
  std::optional<ContextCompressionFeatureSpec> context_compression;
  std::optional<ToolDisclosureFeatureSpec> tool_disclosure;
  std::optional<VoiceListenerFeatureSpec> voice_listener;
  std::optional<VoiceMakerFeatureSpec> voice_maker;
  std::optional<SecuredConnectionFeatureSpec> secured_connection;
  std::optional<ExternalAppHostConfig> app_host;
  InferenceRuntimeSettings inference;
  WorkerGroupSpec worker_group;
  GatewaySettings gateway;
  std::vector<RuntimeGpuNode> runtime_gpu_nodes;
  std::vector<NodeInventory> nodes;
  std::vector<DiskSpec> disks;
  std::vector<InstanceSpec> instances;
  std::vector<PlaneLinkSpec> plane_links;
};

struct ComposeVolume {
  std::string source;
  std::string target;
  bool read_only = false;
};

// Internal planner output, never read from instance labels or environment.
enum class VoiceMakerComponent { None, Gateway, Model };
enum class InferenceComponent { None, Model, Worker, Interaction, Link };

struct ComposeService {
  std::string name;
  std::string image;
  std::string command;
  std::vector<std::string> depends_on;
  std::map<std::string, std::string> environment;
  std::map<std::string, std::string> labels;
  std::vector<ComposeVolume> volumes;
  std::vector<PublishedPort> published_ports;
  std::vector<std::string> extra_hosts;
  std::vector<std::string> network_aliases;
  std::vector<std::string> security_opts;
  // Container hardening of a normal (not model boundary) service.
  std::optional<std::string> user;
  bool read_only_root = false;
  std::vector<std::string> tmpfs;
  std::vector<std::string> cap_drop;
  // Internal planner output for the skill-runner service, never read from
  // instance labels or environment. Only this service may use
  // `systempaths=unconfined`: bubblewrap mounts a new /proc for each program.
  bool program_sandbox = false;
  VoiceMakerComponent voice_maker_component = VoiceMakerComponent::None;
  InferenceComponent inference_component = InferenceComponent::None;
  bool privileged = false;
  bool use_nvidia_runtime = false;
  std::optional<std::string> gpu_device;
  std::vector<std::string> gpu_devices;
  // Host-admitted hardware groups, never deserialized from desired state.
  std::vector<unsigned int> device_group_ids;
  std::optional<std::string> shm_size;
  std::optional<int> memory_limit_mb;
  std::optional<int> memory_swap_limit_mb;
  std::string healthcheck;
  int healthcheck_interval_sec = 15;
  int healthcheck_timeout_sec = 5;
  int healthcheck_retries = 10;
  int healthcheck_start_period_sec = 0;
  std::string gpu_backend = "cuda";
};

struct ModelControlSeed {
  std::string target_root;
  // Exact output of the trusted bootstrap builder, set by hostd before execution.
  std::string active_model_json;
  std::map<std::string, std::string> runtime_configs;
};

struct NodeComposePlan {
  std::string plane_name;
  std::string node_name;
  std::vector<DiskSpec> disks;
  std::vector<ComposeService> services;
  std::vector<ModelControlSeed> model_control_seeds;
  // The log options of a container that has none of its own.
  ContainerLoggingConfig logging;
};

std::string ToString(InstanceRole role);
std::string ToString(DiskKind kind);
std::string ToString(GpuShareMode mode);
GpuShareMode ParseGpuShareMode(const std::string& value);
std::string ToString(PlacementMode mode);
PlacementMode ParsePlacementMode(const std::string& value);
std::string ToString(PlaneMode mode);
PlaneMode ParsePlaneMode(const std::string& value);
std::string ToString(HostExecutionMode mode);
HostExecutionMode ParseHostExecutionMode(const std::string& value);

}  // namespace naim
