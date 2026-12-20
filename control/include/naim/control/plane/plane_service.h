#pragma once

#include <memory>
#include <string>
#include <nlohmann/json.hpp>
#include "naim/control/plane/plane_lifecycle_support.h"
#include "naim/control/settings/control_settings.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

class PlaneService final {
 public:
  PlaneService(
      std::string db_path,
      std::shared_ptr<const PlaneLifecycleSupport> lifecycle_support,
      const ControlSettings& settings);

  int StartPlane(std::ostream& out, const std::string& plane_name) const;
  int StopPlane(std::ostream& out, const std::string& plane_name) const;
  int DeletePlane(std::ostream& out, const std::string& plane_name) const;
  // Stops the plane and starts it. Throws PlaneStartRefused when the start
  // fails and the plane stays stopped.
  int RestartPlane(std::ostream& out, const std::string& plane_name) const;

 private:
  int StartSinglePlane(std::ostream& out, const std::string& plane_name) const;
  int StopSinglePlane(std::ostream& out, const std::string& plane_name) const;
  int DeleteSinglePlane(std::ostream& out, const std::string& plane_name) const;
  bool FinalizeDeletedPlaneIfReady(
      naim::ControllerStore& store,
      const std::string& plane_name) const;
  std::string ResolveArtifactsRoot(
      naim::ControllerStore& store,
      const naim::PlaneRecord& plane,
      const std::string& plane_name) const;

  std::string db_path_;
  std::shared_ptr<const PlaneLifecycleSupport> lifecycle_support_;
  const ControlSettings& settings_;

};

}  // namespace naim::controller
