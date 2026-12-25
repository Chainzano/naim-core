#include "naim/runtime/model_runtime_paths.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <stdexcept>

namespace naim {

std::string ModelRuntimePaths::ControlRoot(const std::string& plane_name) const {
  if (plane_name.empty() || !std::all_of(plane_name.begin(), plane_name.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '_' || ch == '-';
      })) {
    throw std::invalid_argument("Model runtime needs an admitted plane name");
  }
  return (std::filesystem::path("/var/lib/naim-node/model-runtime-control") / plane_name).generic_string();
}

std::string ModelRuntimePaths::DataRoot(const std::string& plane_name, const std::string& instance_name) const {
  // Reuse the exact identifier check for both trusted path components.
  (void)ControlRoot(instance_name);
  (void)ControlRoot(plane_name);
  return (std::filesystem::path("/var/lib/naim-node/model-runtime-data") /
          plane_name / instance_name).generic_string();
}

}  // namespace naim
