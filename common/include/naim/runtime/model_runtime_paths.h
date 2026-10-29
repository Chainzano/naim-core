#pragma once

#include <string>

namespace naim {

// Host-only paths admitted from trusted plan identifiers.
class ModelRuntimePaths final {
 public:
  std::string ControlRoot(const std::string& plane_name) const;
  std::string DataRoot(const std::string& plane_name, const std::string& instance_name) const;
};

}  // namespace naim
