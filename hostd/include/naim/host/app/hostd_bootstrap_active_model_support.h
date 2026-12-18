#pragma once

#include <map>
#include <mutex>
#include <optional>
#include <string>

#include "naim/host/app/hostd_bootstrap_model_artifact_support.h"
#include "naim/host/app/hostd_desired_state_path_support.h"
#include "naim/host/app/hostd_local_state_path_support.h"
#include "naim/host/app/hostd_local_state_repository.h"
#include "naim/state/models.h"

namespace naim::hostd {

class HostdBootstrapActiveModelSupport final {
 public:
  explicit HostdBootstrapActiveModelSupport(
      const HostdBootstrapModelArtifactSupport& artifact_support);

  // This receipt is produced in the trusted bootstrap call. It is not read
  // from the shared disk or the writable model control directory.
  void ClearPreparedModelSeed(const DesiredState& state, const std::string& node_name) const;
  std::optional<std::string> PreparedModelSeed(
      const DesiredState& state, const std::string& node_name) const;

  std::string BootstrapRuntimeModelPath(
      const naim::DesiredState& state,
      const std::string& target_host_path) const;
  void PrepareBootstrapActiveModel(
      const naim::DesiredState& state,
      const std::string& node_name,
      const std::string& target_host_path,
      const std::optional<std::string>& runtime_model_path_override = std::nullopt) const;

 private:
  mutable std::mutex prepared_mutex_;
  mutable std::map<std::string, std::pair<std::string, std::string>> prepared_seeds_;
  const HostdBootstrapModelArtifactSupport& artifact_support_;
  HostdLocalStatePathSupport local_state_path_support_;
  HostdLocalStateRepository local_state_repository_;
};

}  // namespace naim::hostd
