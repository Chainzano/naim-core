#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "naim/control/infra/runtime_result.h"
#include "naim/state/models.h"

namespace naim::controller {

// Sends requests to an application of a plane.
class PlaneAppService final {
 public:
  // An empty `path_suffix` asks for the health of the application. Empty when
  // the plane does not publish the application.
  std::optional<RuntimeResult> Send(
      const std::string& db_path, const DesiredState& desired_state, const std::string& app_name,
      const std::string& method, const std::string& path_suffix, const std::string& body,
      const std::vector<std::pair<std::string, std::string>>& headers) const;

 private:
  static const InstanceSpec* FindInstance(const DesiredState& desired_state,
                                          const std::string& app_name);
  static std::string UpstreamPath(const std::string& path_suffix);
};

}  // namespace naim::controller
