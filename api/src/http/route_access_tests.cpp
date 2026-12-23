#include "naim/api/http/route_access.h"

#include <iostream>
#include <stdexcept>
#include <string>

using naim::HttpRequest;

namespace {

using Check = naim::controller::RouteAccess::Check;

void Expect(const std::string& method, const std::string& path, Check check) {
  HttpRequest request;
  request.method = method;
  request.path = path;
  if (naim::controller::RouteAccess::Of(naim::controller::RoutedRequest(request)) != check) {
    throw std::runtime_error("wrong access check for " + method + " " + path);
  }
}

// The check belongs to the route that answers. Text of another feature in an
// argument or in a forwarded path must not select another check.
void TestForwardedPathKeepsTheCheck() {
  for (const std::string text : {"interaction", "subjects", "skill-authoring", "office", "skills",
                                 "knowledge-vault", "reflection"}) {
    Expect("POST", "/api/v1/planes/p/apps/app/" + text + "/status", Check::kPlane);
    Expect("GET", "/api/v1/planes/p/voice-maker/" + text + "/status", Check::kPlane);
    Expect("GET", "/api/v1/planes/p/webgateway/" + text + "/status", Check::kPlaneBrowsing);
    Expect("GET", "/api/v1/planes/p/knowledge-vault/" + text + "/status", Check::kKnowledgeVault);
    Expect("GET", "/api/v1/planes/p/office/" + text + "/status", Check::kPlaneOffice);
    Expect("GET", "/api/v1/planes/p/skills/" + text, Check::kPlane);
    Expect("DELETE", "/api/v1/planes/" + text, Check::kController);
  }
}

// A named office operation has the check of the forwarded path.
void TestOfficeGoals() {
  for (const std::string path : {"goals", "goals/g/answer", "goals/g/cancel", "approvals/a"}) {
    for (const std::string method : {"GET", "POST", "DELETE"}) {
      Expect(method, "/api/v1/planes/p/office/" + path, Check::kPlaneOffice);
    }
  }
}

void TestUnknownPathNeedsAController() {
  for (const std::string path :
       {"/api/v1/planes/p/unknown", "/api/v1/planes/p/interaction/unknown",
        "/api/v1/planes/p/interaction/status/", "/api/v1/planes//interaction/status",
        "/api/v1/planes/a/b/interaction/status", "/api/v1/planes/p/skills/s/unknown",
        "/api/v1/planes/p/apps", "/api/v1/planes/p/reflection/more", "/api/v1/unknown",
        "/api/v1/knowledge-vault"}) {
    Expect("GET", path, Check::kController);
    Expect("POST", path, Check::kController);
  }
}

void TestPlaneSkillPermissions() {
  Expect("GET", "/api/v1/planes/p/skills/s", Check::kPlane);
  Expect("PATCH", "/api/v1/planes/p/skills/s", Check::kController);
  Expect("DELETE", "/api/v1/planes/p/skills/s", Check::kController);
  Expect("POST", "/api/v1/planes/p/skills/s/attach", Check::kController);
}

void TestNodeRoutes() {
  Expect("GET", "/api/v1/hostd/hosts", Check::kNodeOperator);
  Expect("POST", "/api/v1/hostd/hosts/node/pool", Check::kNodeOperator);
  Expect("POST", "/api/v1/hostd/hosts/node/unknown", Check::kController);
  Expect("POST", "/api/v1/hostd/unknown", Check::kController);
  Expect("GET", "/index.html", Check::kNone);
}

void TestWrongMethodKeepsTheCheck() {
  Expect("PUT", "/api/v1/planes/p/skills", Check::kPlane);
  Expect("PUT", "/api/v1/hostd/hosts", Check::kNodeOperator);
  Expect("GET", "/api/v1/planes/p/reflection", Check::kPlaneReflection);
  Expect("PUT", "/api/v1/planes/p/interaction/status", Check::kHandler);
  Expect("DELETE", "/api/v1/planes/p/start", Check::kController);
}

}  // namespace

int route_access_tests() {
  TestForwardedPathKeepsTheCheck();
  TestOfficeGoals();
  TestUnknownPathNeedsAController();
  TestPlaneSkillPermissions();
  TestNodeRoutes();
  TestWrongMethodKeepsTheCheck();
  std::cout << "route_access_tests passed\n";
  return 0;
}
