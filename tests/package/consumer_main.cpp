#include <iostream>
#include <optional>

#include "naim/api/http/controller_listener_policy.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/host/app/hostd_bootstrap_model_artifact_support.h"
#include "naim/http/controller_http_transport.h"
#include "naim/operations/operation_registry.h"

int main() {
  const auto target =
      ParseControllerEndpointTarget("http://127.0.0.1:18080/api");
  const auto listen_hosts =
      naim::controller::serve_support::ControllerListenerPolicy()
          .AdditionalListenHosts("127.0.0.1", std::nullopt);
  const auto timestamp =
      naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const bool model_directory = naim::hostd::HostdBootstrapModelArtifactSupport::
      LooksLikeRecognizedModelDirectory("/naim-package-check/missing");
  const bool has_operations =
      naim::operations::OperationRegistry::Find("planes.list") != nullptr;
  if (target.port != 18080 || timestamp.empty() || model_directory ||
      !has_operations) {
    std::cerr << "installed Naim package check failed\n";
    return 1;
  }
  std::cout << "installed Naim package: ok (" << listen_hosts.size()
            << " additional listen hosts)\n";
  return 0;
}
