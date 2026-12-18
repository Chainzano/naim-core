#pragma once

#include <optional>
#include <string>

namespace naim::controller {

class ControllerRequestSupport {
 public:
  std::string ResolveArtifactsRoot(
      const std::optional<std::string>& artifacts_root_arg,
      const std::string& fallback_artifacts_root) const;
};

}  // namespace naim::controller
