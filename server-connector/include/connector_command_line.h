#pragma once

#include <naim/runtime/command_line.h>

namespace naim::connector_server {
class ConnectorCommandLine : public CommandLine {
public:
  // CommandLine interface
public:
  ConnectorCommandLine(int argc, char **argv);
  void PrintUsage(std::ostream &output) const;

  std::optional<std::string> listen_host() const;

  std::optional<int> listen_port() const;

  std::optional<std::string> db() const;
};

} // namespace naim::connector_server
