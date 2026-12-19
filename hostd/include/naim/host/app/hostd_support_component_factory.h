#pragma once

#include <memory>
#include <string_view>

namespace naim::hostd {

struct NodeAgentSettings;
class HostdAppControllerSupport;
class HostdAppObservationSupport;
class HostdAppAssignmentSupport;

class HostdSupportComponentFactory final {
 public:
  std::unique_ptr<HostdAppControllerSupport> CreateBackendSupport(std::string_view program) const;
  std::unique_ptr<HostdAppObservationSupport> CreateObservationSupport() const;
  std::unique_ptr<HostdAppAssignmentSupport> CreateAssignmentSupport(
      std::string_view program, const NodeAgentSettings& settings) const;
};

}  // namespace naim::hostd
