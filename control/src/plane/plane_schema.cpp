#include "naim/control/plane/plane_schema.h"

namespace naim::controller {

const nlohmann::json& PlaneSchema::Document() {
  static const auto document = nlohmann::json::parse(
#include "plane_schema.inc"
  );
  return document;
}

}  // namespace naim::controller
