#include "naim/control/plane/plane_schema.h"

namespace naim::controller {

const nlohmann::json& PlaneSchema::Document() {
  static const auto document = nlohmann::json::parse(
#ifdef _MSC_VER
#include "msvc/plane_schema.inc"
#else
#include "plane_schema.inc"
#endif
  );
  return document;
}

}  // namespace naim::controller
