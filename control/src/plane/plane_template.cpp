#include "naim/control/plane/plane_template.h"

#include <optional>

namespace naim::controller {

std::optional<nlohmann::json> PlaneTemplate::Of(const std::string& plane_mode) {
  static const auto templates = nlohmann::json::parse(
#include "plane_templates.inc"
  );
  const auto found = templates.find(plane_mode);
  if (found == templates.end()) {
    return std::nullopt;
  }
  return std::make_optional(*found);
}

}  // namespace naim::controller
