#include "naim/runtime/infer/runtime/vllm_launch_argument_builder.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <stdexcept>

namespace naim::infer {

std::string
BuildVllmRuntimePythonPath(const std::string &hook_path,
                           const std::string &existing_python_path) {
  if (hook_path.empty()) {
    throw std::invalid_argument("vLLM runtime hook path must not be empty");
  }
  if (existing_python_path.empty()) {
    return hook_path;
  }
  return hook_path + ":" + existing_python_path;
}

bool IsVllmTurboQuantKvCacheDtype(const std::string &value) {
  return value == "turboquant_3bit_nc" || value == "turboquant_4bit_nc" ||
         value == "turboquant_k3v4_nc" || value == "turboquant_k8v4";
}

std::string ResolveVllmFlashInferWorkspaceBase(const RuntimeConfig &config) {
  if (const char* cache = std::getenv("NAIM_MODEL_RUNTIME_CACHE"); cache != nullptr && *cache != '\0') {
    return (std::filesystem::path(cache) / "flashinfer-workspace").string();
  }
  if (!config.model_cache_dir.empty()) {
    return (std::filesystem::path(config.model_cache_dir) /
            "flashinfer-workspace")
        .string();
  }
  if (!config.models_root.empty()) {
    return (std::filesystem::path(config.models_root) / "cache" /
            "flashinfer-workspace")
        .string();
  }
  return (std::filesystem::path("/tmp") / "naim-vllm-cache" /
          "flashinfer-workspace")
      .string();
}

std::vector<std::string> VllmLaunchArgumentBuilder::Build(
    const RuntimeConfig &config, const std::string &model_ref,
    const std::optional<std::string> &served_model_name,
    bool use_fp8_scale_artifact, bool use_turboquant_kv_cache) const {
  std::vector<std::string> args = {"python3"};
  if (use_fp8_scale_artifact) {
    args.push_back("/runtime/infer/vllm/naim_vllm_entrypoint.py");
  } else {
    args.push_back("-m");
    args.push_back("vllm.entrypoints.openai.api_server");
  }

  std::set<std::string> options;
  const auto add_option = [&](const std::string &key,
                              const std::string &value) {
    if (value.empty()) {
      return;
    }
    if (!options.insert(key).second) {
      throw std::runtime_error("duplicate vLLM launch option: " + key);
    }
    args.push_back(key);
    args.push_back(value);
  };
  const auto add_flag = [&](const std::string &key, bool enabled) {
    if (!enabled) {
      return;
    }
    if (!options.insert(key).second) {
      throw std::runtime_error("duplicate vLLM launch option: " + key);
    }
    args.push_back(key);
  };

  add_option("--host", "127.0.0.1");
  add_option("--port", std::to_string(config.llama_port));
  add_option("--model", model_ref);
  add_option("--max-model-len",
             std::to_string(std::max(1, config.max_model_len)));
  add_option("--tensor-parallel-size",
             std::to_string(std::max(1, config.tensor_parallel_size)));
  add_option("--pipeline-parallel-size",
             std::to_string(std::max(1, config.pipeline_parallel_size)));
  add_flag("--enable-expert-parallel", config.enable_expert_parallel);
  add_option("--max-num-seqs",
             std::to_string(std::max(1, config.max_num_seqs)));
  if (config.max_num_batched_tokens > 0) {
    add_option("--max-num-batched-tokens",
               std::to_string(config.max_num_batched_tokens));
  }
  add_option("--gpu-memory-utilization",
             std::to_string(config.gpu_memory_utilization));
  if (config.kv_cache_memory_bytes > 0) {
    add_option("--kv-cache-memory-bytes",
               std::to_string(config.kv_cache_memory_bytes));
  }
  if (config.distributed_backend == "mp" ||
      config.distributed_backend == "ray") {
    add_option("--distributed-executor-backend", config.distributed_backend);
  }
  if (config.dtype != "auto") {
    add_option("--dtype", config.dtype);
  }
  if (config.tokenizer_mode != "auto") {
    add_option("--tokenizer-mode", config.tokenizer_mode);
  }
  add_option("--quantization", config.quantization);
  add_option("--quantization-config", config.quantization_config);
  if (config.kv_cache_dtype != "auto") {
    add_option("--kv-cache-dtype", config.kv_cache_dtype);
  }
  add_option("--reasoning-parser", config.reasoning_parser);
  // At a reasoning budget vLLM writes reasoning_end_str. A transition
  // sentence before the end marker closes the reasoning, so the answer does
  // not start after a broken sentence.
  // Without a reasoning parser vLLM does not separate reasoning, so there is
  // no reasoning end to close.
  if (!config.reasoning_end_text.empty() && !config.reasoning_parser.empty()) {
    const std::string marker =
        config.reasoning_parser == "inkling" ? "<|end_message|>" : "</think>";
    add_option("--reasoning-config",
               nlohmann::json{{"reasoning_end_str",
                               "\n\n" + config.reasoning_end_text + "\n" +
                                   marker}}
                   .dump());
  }
  add_option("--tool-call-parser", config.tool_call_parser);
  add_flag("--enable-auto-tool-choice", config.enable_auto_tool_choice);
  add_flag("--language-model-only", config.language_model_only);
  add_flag("--calculate-kv-scales", config.calculate_kv_scales &&
                                        !use_fp8_scale_artifact &&
                                        !use_turboquant_kv_cache);
  if (config.prefix_match_unit < 0 ||
      (config.prefix_match_unit > 0 && !config.enable_prefix_caching)) {
    throw std::invalid_argument("vLLM prefix match unit requires enabled "
                                "prefix caching and a non-negative value");
  }
  // vLLM caches prefixes by default, so a disabled cache needs the explicit
  // flag. Managed inference requires a plane without a prefix cache.
  add_flag("--enable-prefix-caching", config.enable_prefix_caching);
  add_flag("--no-enable-prefix-caching", !config.enable_prefix_caching);
  if (config.prefix_match_unit > 0) {
    add_option("--prefix-match-unit", std::to_string(config.prefix_match_unit));
  }
  if (!config.speculative_config.empty()) {
    add_option("--speculative-config", config.speculative_config.dump());
  }
  if (!config.compilation_config.empty()) {
    add_option("--compilation-config", config.compilation_config.dump());
  }
  if (config.moe_backend != "auto") {
    add_option("--moe-backend", config.moe_backend);
  }
  if (config.attention_backend != "auto") {
    add_option("--attention-backend", config.attention_backend);
  }
  if (config.gdn_prefill_backend != "auto") {
    add_option("--gdn-prefill-backend", config.gdn_prefill_backend);
  }
  add_flag("--no-enable-flashinfer-autotune", !config.flashinfer_autotune);
  if (config.trust_remote_code)
    throw std::runtime_error("Serving executable remote model code requires operator review");
  add_flag("--enforce-eager", config.enforce_eager);
  if (served_model_name.has_value()) {
    add_option("--served-model-name", *served_model_name);
  }
  return args;
}

} // namespace naim::infer
