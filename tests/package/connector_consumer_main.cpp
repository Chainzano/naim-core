#include <iostream>

#include "naim/connector/connector_relay.h"

// Links Naim::Connector without Naim::Control.
int main() {
  // The relay starts no server. The check is that the program links.
  const naim::connector_server::ConnectorRelay relay(nlohmann::json::array(), "", 1);
  std::cout << "installed Naim connector: ok\n";
  return 0;
}
