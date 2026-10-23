#include <connector_command_line.h>
#include <connector_runtime_config_loader.h>
#include <iostream>

int main(int argc, char** argv) {
  try {
    naim::connector_server::ConnectorCommandLine cli(argc, argv);

    const naim::connector_server::ConnectorRuntimeConfigLoader config_loader;
    naim::connector_server::ConnectorRuntimeConfig config =
      config_loader.LoadFromEnvironment();

    config.listen_host = cli.listen_host().value_or(config.listen_host);
    config.listen_port = cli.listen_port().value_or(config.listen_port);

    std::cout << "[naim-server-connector] booting service=" << config.service_id << std::endl;
    std::cout << "[naim-server-connector] listen=" << config.listen_host << ":" << config.listen_port << "\n";
    std::cout.flush();

    naim::connector_server::ConnectorServer server(std::move(config));
    return server.Run();
  } catch (const std::exception& error) {
    std::cerr << "naim-server-connector: " << error.what() << "\n";
    return 1;
  }
}
