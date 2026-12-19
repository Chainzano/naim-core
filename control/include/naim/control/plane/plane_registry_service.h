#pragma once

#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/plane/plane_lifecycle_support.h"
#include "naim/control/plane/plane_registry_query_support.h"
#include "naim/control/settings/control_settings.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

class PlaneRegistryService {
 public:
  PlaneRegistryService(
      std::shared_ptr<const PlaneLifecycleSupport> lifecycle_support,
      std::shared_ptr<const PlaneRegistryQuerySupport> query_support,
      const ControlSettings& settings);

  nlohmann::json BuildPlanesPayload(const std::string& db_path) const;

 private:
  std::shared_ptr<const PlaneLifecycleSupport> lifecycle_support_;
  std::shared_ptr<const PlaneRegistryQuerySupport> query_support_;
  const ControlSettings& settings_;
};

}  // namespace naim::controller
