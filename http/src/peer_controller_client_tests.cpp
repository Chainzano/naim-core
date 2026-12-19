#include "naim/http/peer_controller_client.h"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {

using naim::controller::PeerControllerClient;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

template <typename Operation>
void ExpectRefused(const Operation& operation, const std::string& message) {
  try {
    operation();
  } catch (const std::invalid_argument&) {
    return;
  }
  throw std::runtime_error(message);
}

void TestEndpoint() {
  Expect(PeerControllerClient::Endpoint("https://example.invalid/naim/") ==
                 "https://example.invalid/naim" &&
             PeerControllerClient::Endpoint("http://[::1]:18084/") == "http://[::1]:18084",
         "controller URL parsing lost a base path or IPv6 address");
  for (const auto* wrong :
       {"file:///tmp/private", "https://user:password@example.invalid",
        "https://example.invalid?token=value", "http://example.invalid:99999"}) {
    ExpectRefused([&] { PeerControllerClient::Endpoint(wrong); },
                  "an unsafe controller address was accepted");
  }
}

void TestUnknownPath() {
  ExpectRefused([] { PeerControllerClient::Send("http://127.0.0.1:1", "/api/v1/state", {}); },
                "a path that is not an exchange path was accepted");
}

}  // namespace

int peer_controller_client_tests() {
  TestEndpoint();
  TestUnknownPath();
  std::cout << "peer controller client tests passed\n";
  return 0;
}
