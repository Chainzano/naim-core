#pragma once

#include "backend/hostd_backend.h"
#include <cstdint>
#include <nlohmann/json.hpp>

namespace naim::hostd {

// Container timestamps exclude input transfer and result publication.
std::int64_t TrainingGpuMilliseconds(const nlohmann::json &state, int count,
                                     std::int64_t now_ns);
void ActivateTrainingGpuLease(nlohmann::json &job, const std::string &node,
                              HostdBackend &backend, int assignment);
void ReportTrainingGpuLease(const nlohmann::json &job,
                            const nlohmann::json &state,
                            const std::string &node, HostdBackend &backend,
                            int assignment);

} // namespace naim::hostd
