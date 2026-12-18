#pragma once

#include "naim/runtime/infer/app/infer_command_line.h"
#include "naim/runtime/infer/runtime/infer_control_support.h"
#include "naim/runtime/infer/runtime/infer_runtime_types.h"

namespace naim::infer::model_cache_support {

void PreloadModel(
    const RuntimeConfig& config,
    const InferCommandLineOptions& args,
    bool apply);

int CacheStatus(
    const RuntimeConfig& config,
    const InferCommandLineOptions& args);

void SwitchModel(
    const RuntimeConfig& config,
    const control_support::RuntimeProfile& profile,
    const InferCommandLineOptions& args,
    bool apply);

}  // namespace naim::infer::model_cache_support
