#include "naim/connector/connector_server_tests.h"

#include <stdexcept>
#include <string>

#include "naim/connector/connector_command_line.h"

// The program has no command: the first argument is already an option.
int connector_command_line_tests() {
  std::string program = "naim-server-connector";
  std::string host_option = "--listen-host";
  std::string host = "127.0.0.2";
  std::string port_option = "--listen-port";
  std::string port = "123";
  char* arguments[] = {program.data(), host_option.data(), host.data(), port_option.data(),
                       port.data()};
  const naim::connector_server::ConnectorCommandLine command_line(5, arguments);
  if (command_line.listen_host() != host || command_line.listen_port() != 123 ||
      command_line.db().has_value()) {
    throw std::runtime_error("the connector does not read its first option");
  }
  return 0;
}
