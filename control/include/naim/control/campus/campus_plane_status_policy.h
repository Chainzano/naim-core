#pragma once

#include <string>
#include <vector>

#include "naim/control/campus/campus_snapshot.h"

namespace naim::controller {

// Gives one campus status to a plane. The statuses in order of priority:
// the plane state when it is not "running" (stopped, deleting), alarm,
// updating, starting, slow, ok.
class CampusPlaneStatusPolicy final {
 public:
  // A GPU at or above this temperature makes its node hot.
  static constexpr int kHotGpuTemperatureC = 85;

  CampusPlaneStatus Evaluate(const CampusPlaneFacts& facts) const;
  // True for a runtime phase that tells that the instance failed.
  bool IsFailedPhase(const std::string& runtime_phase) const;

 private:
  static void AddReasons(CampusPlaneStatus* status, const std::string& prefix,
                         const std::vector<std::string>& names);
};

}  // namespace naim::controller
