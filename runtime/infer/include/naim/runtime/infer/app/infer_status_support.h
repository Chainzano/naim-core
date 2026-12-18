#pragma once

#include <string>

#include "naim/runtime/infer/runtime/infer_runtime_types.h"

namespace naim::infer::status_support {

void PrintGatewayPlan(const RuntimeConfig& config, bool apply);
int PrintGatewayStatus(const RuntimeConfig& config);
int PrintStatus(const RuntimeConfig& config, const std::string& backend, bool apply);
void StopRuntime(const RuntimeConfig& config, bool apply, const std::string& backend);
int RunDoctor(const RuntimeConfig& config, const std::string& checks);
// Writes a status that is not ready, with the reason and the detail of a
// failed check. started_at is the start time of the failed launch.
void SaveDoctorFailureStatus(
    const RuntimeConfig& config,
    const std::string& backend,
    const std::string& reason,
    const std::string& detail,
    const std::string& started_at = {});

}  // namespace naim::infer::status_support
