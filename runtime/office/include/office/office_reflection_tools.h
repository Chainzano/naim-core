#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace naim::office {

// The built-in reflection tools of the plane (OfficeReflectionCatalog). The
// office runs them itself; the controller does the work.
class OfficeReflectionTools {
 public:
  virtual ~OfficeReflectionTools() = default;
  // Runs `tool` and returns its result object. Throws std::runtime_error with
  // the reason when the tool or the transport fails.
  virtual nlohmann::json Run(const std::string& tool, const nlohmann::json& arguments) = 0;
};

}  // namespace naim::office
