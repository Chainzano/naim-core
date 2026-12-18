#include "naim/connector/connector_command_line.h"
#include "naim/connector/connector_runtime_config_loader.h"
#include <iostream>

int main(int argc, char **argv) {
  try {
    naim::connector_server::ConnectorCommandLine cli(argc, argv);

    const naim::connector_server::ConnectorRuntimeConfigLoader config_loader;
    naim::connector_server::ConnectorRuntimeConfig config =
        config_loader.LoadFromEnvironment();

    config.listen_host = cli.listen_host().value_or(config.listen_host);
    config.listen_port = cli.listen_port().value_or(config.listen_port);
    config.db_path = cli.db().value_or(config.db_path);

    std::cout << "[naim-server-connector] booting service=" << config.service_id
              << std::endl;
    std::cout << "[naim-server-connector] listen=" << config.listen_host << ":"
              << config.listen_port << "\n";
    if (config.db_path.empty()) {
      std::cout << "[naim-server-connector] persistence=disabled\n";
    } else {
      std::cout << "[naim-server-connector] persistence db=" << config.db_path
                << " (status history limit " << config.status_history_limit
                << ")\n";
    }
    std::cout.flush();

    naim::connector_server::ConnectorServer server(std::move(config));
    return server.Run();
  } catch (const std::exception &error) {
    std::cerr << "naim-server-connector: " << error.what() << "\n";
    return 1;
  }
}
