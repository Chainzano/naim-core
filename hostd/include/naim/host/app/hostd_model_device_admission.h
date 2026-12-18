#pragma once

#include <filesystem>
#include <vector>

#include "naim/state/models.h"

namespace naim::hostd {

// Local host admission for the exact devices selected by the trusted plan.
// Group IDs never come from a request, instance environment or model status.
class HostdModelDeviceAdmission final {
 public:
  NodeComposePlan Admit(const NodeComposePlan& plan) const;

 private:
  void AdmitDevice(const std::filesystem::path& path, unsigned int model_uid,
                   std::vector<unsigned int>& groups) const;
};

}  // namespace naim::hostd
