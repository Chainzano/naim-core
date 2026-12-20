#include <httplib.h>

#include <CLI/CLI.hpp>
#include <iostream>
#include <optional>

#include "naim/api/http/controller_listener_policy.h"
#include "naim/api/server/control_node.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/core/stop_signal.h"
#include "naim/host/app/hostd_bootstrap_model_artifact_support.h"
#include "naim/http/controller_http_transport.h"
#include "naim/install/install/node_install_service.h"
#include "naim/operations/operation_registry.h"

using naim::ParseControllerEndpointTarget;

int main() {
  const auto target =
      ParseControllerEndpointTarget("http://127.0.0.1:18080/api");
  const auto listen_hosts =
      naim::controller::serve_support::ControllerListenerPolicy("")
          .AdditionalListenHosts("127.0.0.1", std::nullopt);
  const auto timestamp =
      naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  const bool model_directory = naim::hostd::HostdBootstrapModelArtifactSupport::
      LooksLikeRecognizedModelDirectory("/naim-package-check/missing");
  // Packages that only the repository naim-cli uses.
  const bool has_cli_packages =
      CLI::App("naim").get_description() == "naim" && !httplib::Server().is_running();
  const bool has_operations =
      naim::operations::OperationRegistry::Find("planes.list") != nullptr;
  // These objects start nothing. The check is that the program links.
  const naim::controller::ControlNode server({.db_path = "/naim-package-check/missing"});
  const naim::StopSignal stop(naim::controller::ControlNode::kStopLimit);
  const auto services = naim::launcher::NodeInstallService::ServicesOf({"compute", "storage"});
  if (target.port != 18080 || timestamp.empty() || model_directory || !has_cli_packages ||
      !has_operations || stop.Token().stop_requested() || services.size() != 1) {
    std::cerr << "installed Naim package check failed\n";
    return 1;
  }
  std::cout << "installed Naim package: ok (" << listen_hosts.size()
            << " additional listen hosts)\n";
  return 0;
}
