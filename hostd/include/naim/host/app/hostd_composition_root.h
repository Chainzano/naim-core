#pragma once

#include <memory>
#include <string_view>

#include "naim/host/config/node_agent_settings.h"

namespace naim::hostd {

class HostdAppControllerSupport;
class HostdBackendFactory;
class HostdAppObservationSupport;
class HostdObservationService;
class HostdAppAssignmentSupport;
class HostdAssignmentService;
class HostdCli;
class NodeConfigLoader;
class HostdSupportComponentFactory;
class HostdServiceComponentFactory;

class HostdCompositionRoot final {
 public:
  // program: naim::NodeProgram, the program that uses these services. Their
  // settings come from the environment of the program.
  explicit HostdCompositionRoot(std::string_view program);
  ~HostdCompositionRoot();

  HostdCompositionRoot(const HostdCompositionRoot&) = delete;
  HostdCompositionRoot& operator=(const HostdCompositionRoot&) = delete;

  int Run(int argc, char** argv) const;

  const HostdAssignmentService& assignments() const { return *assignment_service_; }
  const HostdObservationService& observations() const { return *observation_service_; }
  const HostdBackendFactory& backends() const { return *backend_factory_; }

 private:
  // The services read it, so it is the first member.
  NodeAgentSettings settings_;
  std::unique_ptr<HostdSupportComponentFactory> support_factory_;
  std::unique_ptr<HostdServiceComponentFactory> service_factory_;
  std::unique_ptr<HostdAppControllerSupport> backend_support_;
  std::unique_ptr<HostdBackendFactory> backend_factory_;
  std::unique_ptr<HostdAppObservationSupport> observation_support_;
  std::unique_ptr<HostdObservationService> observation_service_;
  std::unique_ptr<HostdAppAssignmentSupport> assignment_support_;
  std::unique_ptr<HostdAssignmentService> assignment_service_;
  std::unique_ptr<HostdCli> cli_;
  std::unique_ptr<NodeConfigLoader> config_loader_;
};

}  // namespace naim::hostd
