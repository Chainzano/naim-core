
#include "naim/connector/connector_command_line.h"
#include <ostream>

namespace naim::connector_server {

ConnectorCommandLine::ConnectorCommandLine(int argc, char **argv)
    : CommandLine(argc, argv) {}

void ConnectorCommandLine::PrintUsage(std::ostream &output) const {
  output << "Usage:\n"
         << "  naim-server-connector\n"
         << "  naim-server-connector --listen-host \"localhost\" --listen-port "
            "123\n"
         << "  naim-server-connector --db /var/naim/connector.sqlite\n"
         << "\n";
}

std::optional<std::string> ConnectorCommandLine::listen_host() const {
  return FindOptionValue("--listen-host");
}

std::optional<int> ConnectorCommandLine::listen_port() const {
  return FindIntOption("--listen-port");
}

std::optional<std::string> ConnectorCommandLine::db() const {
  return FindOptionValue("--db");
}

} // namespace naim::connector_server
