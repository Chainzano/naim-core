#pragma once

#include "naim/host/backend/hostd_backend.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>

namespace naim::hostd {

using TrainingGpuReceiptSender =
    std::function<nlohmann::json(const nlohmann::json &)>;
void PrepareTrainingGpuLaunch(const nlohmann::json &job,
                              const std::string &node, int assignment);
void MarkTrainingGpuLaunchRequested(const nlohmann::json &job,
                                    const std::string &node, int assignment);
void QueueTrainingGpuReceipt(const std::filesystem::path &state,
                             const std::string &node,
                             const nlohmann::json &receipt);
void SendTrainingGpuReceipt(const std::filesystem::path &state,
                            const std::string &node,
                            const nlohmann::json &receipt,
                            const TrainingGpuReceiptSender &send);
void RetryTrainingGpuReceipts(const std::filesystem::path &state,
                              const std::string &node,
                              const TrainingGpuReceiptSender &send);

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
