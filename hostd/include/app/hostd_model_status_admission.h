#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>

#include "naim/runtime/runtime_status.h"
#include "naim/state/models.h"

namespace naim::hostd {

// Model-written status is observation. Only the trusted plan supplies authority.
class HostdModelStatusAdmission {
 public:
  std::optional<RuntimeStatus> Load(const std::filesystem::path& path) const;
  RuntimeStatus Admit(RuntimeStatus status, const DesiredState& state,
                      const InstanceSpec& instance) const;

 private:
  // This bound belongs to local status metadata, not prompts, files or generation.
  static constexpr std::size_t kModelStatusMaxBytes = 1024 * 1024;
};

}  // namespace naim::hostd
