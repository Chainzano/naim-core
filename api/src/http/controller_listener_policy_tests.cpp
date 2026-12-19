#include "naim/api/http/controller_listener_policy.h"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

}  // namespace

int controller_listener_policy_tests() {
  using naim::controller::serve_support::ControllerListenerPolicy;
  const ControllerListenerPolicy policy("");

  Expect(policy.AdditionalListenHosts("127.0.0.1", std::nullopt).empty(),
         "one listener is the default");
  Expect(policy.AdditionalListenHosts("127.0.0.1", "127.0.0.1").empty(),
         "identical listeners must not be bound twice");
  Expect(policy.AdditionalListenHosts("0.0.0.0", "10.102.0.1").empty(),
         "wildcard primary already includes the internal interface");
  Expect(policy.AdditionalListenHosts("127.0.0.1", "10.102.0.1") ==
             std::vector<std::string>{"10.102.0.1"},
         "one process must retain both distinct interfaces");
  bool rejected = false;
  try {
    (void)policy.AdditionalListenHosts("127.0.0.1", "0.0.0.0");
  } catch (const std::invalid_argument &) {
    rejected = true;
  }
  Expect(rejected, "internal interface must not expand to all addresses");

  Expect(policy.WebGatewayRoutesEnabledForListener("127.0.0.1"),
         "loopback listener should expose protected WebGateway routes");
  Expect(policy.WebGatewayRoutesEnabledForListener("10.102.0.1"),
         "private listener should expose protected WebGateway routes");
  Expect(!policy.WebGatewayRoutesEnabledForListener("0.0.0.0"),
         "wildcard listener without an internal route must fail closed");

  const ControllerListenerPolicy internal("10.102.0.1");
  Expect(internal.WebGatewayRoutesEnabledForListener("10.102.0.1"),
         "configured internal listener should expose WebGateway routes");
  Expect(internal.WebGatewayRoutesEnabledForListener("0.0.0.0"),
         "wildcard container listener should include the configured internal "
         "route");
  Expect(internal.WebGatewayRoutesEnabledForListener("::"),
         "IPv6 wildcard container listener should include the configured "
         "internal route");
  Expect(!internal.WebGatewayRoutesEnabledForListener("203.0.113.10"),
         "unrelated public listener must keep WebGateway routes disabled");

  const ControllerListenerPolicy named("controller.example.com");
  Expect(!named.WebGatewayRoutesEnabledForListener("0.0.0.0"),
         "wildcard listener must reject a non-private configured address");

  std::cout << "ok: controller-listener-webgateway-policy\n";
  return 0;
}
