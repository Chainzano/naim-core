#include "naim/runtime/infer/runtime/llama_server_launch.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>

#include "naim/runtime/infer/runtime/gpu_memory_preflight.h"
#include "naim/runtime/infer/runtime/llama_prompt_cache_policy.h"
#include "naim/runtime/model_adapter.h"

namespace naim::infer {

namespace {

std::optional<std::string> OptionalString(const nlohmann::json& value, const char* key) {
  if (!value.contains(key) || !value.at(key).is_string()) {
    return std::nullopt;
  }
  return value.at(key).get<std::string>();
}

std::string ResolveLlamaServerPath(const RuntimeConfig& config) {
  const char* override_path = std::getenv("NAIM_LLAMA_SERVER_BIN");
  if (override_path != nullptr && *override_path != '\0') {
    return override_path;
  }
  if (config.runtime_flavor == "turboquant") {
    return "/runtime/bin/turboquant/llama-server";
  }
  return "/runtime/bin/llama-server";
}

int ResolveParallelSlots(const RuntimeConfig& config) {
  return std::max(1, config.max_num_seqs);
}

int ResolveServerCtxSize(const RuntimeConfig& config) {
  const int parallel_slots = ResolveParallelSlots(config);
  return config.ContextPerSlot() * parallel_slots;
}

void LogCommand(const std::vector<std::string>& args) {
  std::ostringstream command_line;
  for (std::size_t index = 0; index < args.size(); ++index) {
    if (index > 0) {
      command_line << ' ';
    }
    command_line << args[index];
  }
  std::cerr << "[naim-inferctl] launching llama-server: " << command_line.str() << std::endl;
}

}  // namespace

std::vector<std::string> BuildLlamaServerArgs(const RuntimeConfig& config,
                                              const nlohmann::json& active_model,
                                              const std::string& model_path,
                                              bool turboquant,
                                              LlamaPrefillBatch batch,
                                              const ValidateLlamaServerArgs& validate) {
  naim::runtime::ModelIdentity model_identity =
      naim::runtime::ModelAdapter::IdentityFromActiveModelJson(active_model);
  if (model_identity.cached_runtime_model_path.empty()) {
    model_identity.cached_runtime_model_path = model_path;
  }
  std::vector<std::string> args = {
      ResolveLlamaServerPath(config),
      "--host",
      "127.0.0.1",
      "--port",
      std::to_string(config.llama_port),
      "--model",
      model_path,
      "--ctx-size",
      std::to_string(ResolveServerCtxSize(config)),
  };
  if (turboquant || config.llama_threads != 0) {
    args.insert(args.end(), {"--threads", std::to_string(config.LlamaThreadsOrDefault())});
  }
  args.insert(args.end(), {
      "--gpu-layers",
      std::to_string(std::max(0, config.llama_gpu_layers)),
      "--parallel",
      std::to_string(ResolveParallelSlots(config)),
      "--cont-batching",
      "--fit",
      "off",
  });
  const auto prompt_cache_args = LlamaPromptCachePolicy{}.LaunchArgs(config);
  args.insert(args.end(), prompt_cache_args.begin(), prompt_cache_args.end());
  // The vendored TurboQuant fork predates --moe-cache-fit.
  naim::runtime::ModelAdapter::AdaptLaunchArgs(&args, model_identity, !turboquant);
  naim::runtime::ModelAdapter::AppendSpeculativeLaunchArgs(&args, config.speculative_config);
  if (validate) {
    validate(config.speculative_config, std::filesystem::path(model_path), args);
  }
  // llama-server writes this message before its end-of-thinking tag when a
  // request reasoning budget is spent.
  if (!config.reasoning_end_text.empty()) {
    args.push_back("--reasoning-budget-message");
    args.push_back(config.reasoning_end_text);
  }
  if (const auto served_model_name = OptionalString(active_model, "served_model_name");
      served_model_name.has_value() && !served_model_name->empty()) {
    args.push_back("--alias");
    args.push_back(*served_model_name);
  }
  LlamaPrefillBatchPolicy::ApplyToArgs(&args, batch);
  return args;
}

std::vector<std::string> ResolveLlamaServerArgs(const RuntimeConfig& config,
                                                const nlohmann::json& active_model,
                                                const std::string& model_path,
                                                bool turboquant,
                                                const ValidateLlamaServerArgs& validate) {
  // Prefill runs in ubatch chunks, so --batch-size and --ubatch-size go up
  // together. Try the largest batch first; the GPU memory preflight (which
  // forwards both flags to llama-fit-params) decides whether the model
  // fits, and a shortage downgrades to the next tier instead of failing the
  // start. The last tier is the stock llama.cpp batch, so the start is
  // never worse than without the prefill optimization.
  std::optional<std::string> shortage;
  for (const auto& tier : LlamaPrefillBatchPolicy::ResolveTiers()) {
    auto args = BuildLlamaServerArgs(config, active_model, model_path, turboquant, tier, validate);
    LogCommand(args);
    shortage = GpuMemoryPreflight::CheckLlamaServer(config, args);
    if (!shortage.has_value()) {
      return args;
    }
    std::cerr << "[naim-inferctl] prefill batch " << tier.batch_size << "/" << tier.ubatch_size
              << " does not fit GPU memory, trying a smaller batch\n";
  }
  throw std::runtime_error(shortage.value_or("no prefill batch tier fits GPU memory"));
}

}  // namespace naim::infer
