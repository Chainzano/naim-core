#pragma once

#include <filesystem>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/host/app/hostd_command_support.h"

namespace naim::hostd {

class HostdTrainingRuntimeCommandSupport final {
public:
  static bool UsesSharedGpuMemory(const std::string &memory_query);
  static std::string ContainerName(const nlohmann::json &payload);
  static void ValidatePayload(const nlohmann::json &payload);
  static std::string ResolveTrainingImage(const nlohmann::json &payload);
  static std::string BuildDockerRunCommand(
      const HostdCommandSupport &command_support, const nlohmann::json &payload,
      const std::filesystem::path &job_file, const std::string &image,
      bool checkpoint_harvest = false, bool result_finalization = false);
};

} // namespace naim::hostd
