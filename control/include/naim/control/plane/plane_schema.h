#pragma once

#include <nlohmann/json.hpp>

namespace naim::controller {

// The JSON Schema of desired state v2 for editors. The controller decides with
// DesiredStateV2Validator; plane_schema_tests keeps the two in agreement.
class PlaneSchema final {
 public:
  static const nlohmann::json& Document();
};

}  // namespace naim::controller
