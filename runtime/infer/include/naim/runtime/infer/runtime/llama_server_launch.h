#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/runtime/infer/runtime/infer_runtime_types.h"
#include "naim/runtime/infer/runtime/llama_prefill_batch.h"

namespace naim::infer {

// Validates a built command line before start (the DFlash2 GGUF check, which
// needs llama headers, stays with LlamaServerRuntime). Empty: no validation.
using ValidateLlamaServerArgs = std::function<void(
    const nlohmann::json& speculative_config,
    const std::filesystem::path& target_path,
    const std::vector<std::string>& args)>;

// Builds the llama-server arguments exactly as production does: base flags,
// prompt-cache policy, model adaptation, speculative decoding, reasoning
// budget message and alias, and finally the prefill batch of one tier
// (applied last, so no profile llama_args entry can override it). The GPU
// memory preflight is not run here; see ResolveLlamaServerArgs.
std::vector<std::string> BuildLlamaServerArgs(
    const RuntimeConfig& config,
    const nlohmann::json& active_model,
    const std::string& model_path,
    bool turboquant,
    LlamaPrefillBatch batch,
    const ValidateLlamaServerArgs& validate = {});

// The command LlamaServerRuntime starts: tries the prefill tiers in order
// and runs GpuMemoryPreflight::CheckLlamaServer on each built command. The
// first tier that fits is returned; a shortage downgrades to the next tier
// instead of failing the start. Throws std::runtime_error with the last
// shortage when no tier fits (the caller records the doctor failure).
std::vector<std::string> ResolveLlamaServerArgs(
    const RuntimeConfig& config,
    const nlohmann::json& active_model,
    const std::string& model_path,
    bool turboquant,
    const ValidateLlamaServerArgs& validate = {});

}  // namespace naim::infer
