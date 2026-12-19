#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

#include "administrator_route_fixture.h"
#include "naim/api/plane/plane_rendering_http_service.h"
#include "naim/state/demo_state.h"
#include "naim/state/sqlite_store.h"

namespace {

using nlohmann::json;
using Fixture = AdministratorRouteFixture<naim::controller::PlaneRenderingHttpService>;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string Path(const std::string& plane, const std::string& kind) {
  return "/api/v1/planes/" + plane + "/rendering/" + kind;
}

void TestOnlyAnAdministrator() {
  Fixture fixture;
  for (const std::string kind : {"compose", "inference"}) {
    fixture.ExpectOnlyAdministrator("GET", Path("ghost", kind));
    Expect(fixture.Call("GET", Path("ghost", kind), fixture.admin_session).status_code == 404,
           "an unknown plane has no " + kind);
  }
}

void TestRendersTheNamedPlane() {
  Fixture fixture;
  auto state = naim::BuildDemoState();
  fixture.store.ReplaceDesiredState(state, 1, 0);
  const auto plane = state.plane_name;
  // A later save of another plane must not change the answer.
  state.plane_name = "later";
  state.plane_mode = naim::PlaneMode::Compute;
  state.inference.runtime_engine = "custom";
  state.disks.clear();
  state.instances.clear();
  fixture.store.ReplaceDesiredState(state, 1, 0);

  const auto compose = fixture.Call("GET", Path(plane, "compose"), fixture.admin_session);
  const auto files = json::parse(compose.body);
  Expect(compose.status_code == 200 && files.at("plane") == plane && !files.at("nodes").empty(),
         "the route must give the files of the named plane: " + compose.body);
  Expect(compose.headers.at("Cache-Control") == "no-store", "the files must not be cached");
  const auto node = files.at("nodes").front();
  Expect(node.at("compose").get<std::string>().contains("services:"), "a Compose file");
  const auto one = fixture.Call("GET", Path(plane, "compose"), fixture.admin_session, nullptr, {},
                                {{"node", node.at("node_name").get<std::string>()}});
  Expect(json::parse(one.body).at("nodes") == json::array({node}), "the file of one node");
  Expect(fixture.Call("GET", Path(plane, "compose"), fixture.admin_session, nullptr, {},
                      {{"node", "ghost"}})
                 .status_code == 404,
         "a node that the plane does not use");

  const auto inference = fixture.Call("GET", Path(plane, "inference"), fixture.admin_session);
  Expect(inference.status_code == 200 &&
             json::parse(inference.body).at("config").at("plane").at("name") == plane,
         "the configuration of the named plane: " + inference.body);
  const auto none = fixture.Call("GET", Path("later", "inference"), fixture.admin_session);
  Expect(none.status_code == 409, "a plane without an inference runtime: " + none.body);
}

}  // namespace

int plane_rendering_http_service_tests() {
  TestOnlyAnAdministrator();
  TestRendersTheNamedPlane();
  std::cout << "plane_rendering_http_service_tests passed\n";
  return 0;
}
