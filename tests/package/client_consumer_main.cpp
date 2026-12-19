#include <iostream>

#include "naim/client/client.h"
#include "naim/client/client_request_error.h"

int main() {
  const naim::client::Client client("https://controller.invalid",
                                    naim::client::ClientCredentials::AccessKey("test"));
  try {
    client.Call({.operation = "planes.get"});
  } catch (const naim::client::ClientRequestError& error) {
    std::cout << "installed Naim::Client: ok (" << error.what() << ")\n";
    return 0;
  }
  std::cerr << "installed Naim::Client check failed\n";
  return 1;
}
