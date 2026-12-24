#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/host/app/hostd_command_support.h"

namespace naim::hostd {

class HostdTrainingRuntimeCommandSupport final {
public:
  static bool UsesSharedGpuMemory(const std::string &memory_query);
  static std::string ContainerName(const nlohmann::json &payload);
  static void ValidatePayload(const nlohmann::json &payload);
  static std::string ResolveTrainingImage(const nlohmann::json &payload);
  // Read only kernel-provided device identities. Do not copy device paths
  // from the assignment into Docker options.
  static std::vector<unsigned int> AdmitRocmDevices(
      const nlohmann::json &training_config,
      std::optional<std::uint64_t> available_host_mib);
  static std::string BuildDockerRunCommand(
      const HostdCommandSupport &command_support, const nlohmann::json &payload,
      const std::filesystem::path &job_file, const std::string &image,
      bool checkpoint_harvest = false, bool result_finalization = false,
      const std::vector<unsigned int> &rocm_render_minors = {});
};

} // namespace naim::hostd
