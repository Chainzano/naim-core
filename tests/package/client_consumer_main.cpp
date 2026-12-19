#include <iostream>

#include "naim/client/client.h"
#include "naim/client/client_request_error.h"
#include "naim/client/plane_editor.h"
#include "naim/client/sha256.h"

int main() {
  const naim::client::Client client("https://controller.invalid",
                                    naim::client::ClientCredentials::AccessKey("test"));
  // It needs OpenSSL.
  if (!naim::client::Sha256::Of("").starts_with("e3b0c442")) {
    std::cerr << "installed Naim::Client has a wrong hash\n";
    return 1;
  }
  const auto patch = naim::client::PlaneEditor::Patch(
      {.plane = "p", .generation = 1, .desired_state = {{"a", 1}}}, {{"a", 2}});
  if (patch != nlohmann::json{{"a", 2}}) {
    std::cerr << "installed Naim::Client makes a wrong patch\n";
    return 1;
  }
  try {
    client.Call({.operation = "planes.get"});
  } catch (const naim::client::ClientRequestError& error) {
    std::cout << "installed Naim::Client: ok (" << error.what() << ")\n";
    return 0;
  }
  std::cerr << "installed Naim::Client check failed\n";
  return 1;
}
