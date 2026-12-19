#include "naim/control/infra/nullable_json.h"

#include "naim/control/infra/controller_time_support.h"

namespace naim::controller {

nlohmann::json NullableJson::Text(const std::string& value) {
  return value.empty() ? nlohmann::json(nullptr) : nlohmann::json(value);
}

nlohmann::json NullableJson::ApiTime(const std::string& value) {
  return Text(value.empty() ? value : ControllerTimeSupport::FormatApiUtcTimestamp(value));
}

}  // namespace naim::controller
