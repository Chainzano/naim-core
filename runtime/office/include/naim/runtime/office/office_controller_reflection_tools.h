#pragma once

#include <string>

#include "naim/runtime/office/office_controller_model.h"
#include "naim/runtime/office/office_reflection_tools.h"

namespace naim::office {

// Runs the reflection tools through the controller route
// POST /api/v1/planes/<plane>/reflection. The office authenticates with the
// plane runtime token, as for its model calls.
class OfficeControllerReflectionTools final : public OfficeReflectionTools {
 public:
  explicit OfficeControllerReflectionTools(OfficeControllerModel::Settings settings);

  nlohmann::json Run(const std::string& tool, const nlohmann::json& arguments) override;

  // A tool call of the controller ends in this time.
  static constexpr int kTimeoutMs = 60000;

 private:
  OfficeControllerModel::Settings settings_;
};

}  // namespace naim::office
