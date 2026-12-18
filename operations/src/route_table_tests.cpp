#include <fstream>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>

#include "naim/operations/exempt_routes.h"
#include "naim/operations/operation_registry.h"
#include "naim/operations/route_table.h"

namespace {

using naim::operations::ExemptRoutes;
using naim::operations::RouteTable;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void ExpectRoute(const std::string& method, const std::string& path, const std::string& pattern,
                 const std::map<std::string, std::string>& arguments = {}) {
  const auto match = RouteTable::Instance().Match(method, path);
  Expect((match ? match->route->path : "") == pattern,
         method + " " + path + " must be the route '" + pattern + "'");
  Expect(!match || match->arguments == arguments, path + " has wrong arguments");
}

void TestEachRouteHasOneOwner() {
  std::set<std::string> names;
  for (const auto& exempt : ExemptRoutes::All()) {
    Expect(names.insert(exempt.name).second, "duplicate exempt route " + exempt.name);
    Expect(exempt.name.starts_with(exempt.category + "."), exempt.name + " has a wrong category");
    Expect(!exempt.reason.empty(), exempt.name + " has no reason");
  }
  for (const auto& route : RouteTable::Instance().Routes()) {
    Expect(route.operations.empty() == (route.exempt != nullptr),
           route.method + " " + route.path + " must have an operation or an exempt entry");
    // Only the node resources have an entry for training and for storage.
    Expect(route.operations.size() < 2 || route.path == "/api/v1/training/resources",
           route.method + " " + route.path + " has more than one operation");
    Expect((route.method == "*") == route.path.ends_with("/{path*}"),
           route.path + ": only a forwarded prefix takes all methods");
  }
}

void TestMatch() {
  ExpectRoute("GET", "/api/v1/planes", "/api/v1/planes");
  ExpectRoute("GET", "/api/v1/planes/maglev", "/api/v1/planes/{id}", {{"id", "maglev"}});
  ExpectRoute("POST", "/api/v1/hostd/assignments/next", "/api/v1/hostd/assignments/next");
  ExpectRoute("POST", "/api/v1/hostd/assignments/7/applied",
              "/api/v1/hostd/assignments/{id}/{action}", {{"id", "7"}, {"action", "applied"}});
  // The exact path has only POST. The request is not DELETE {id}.
  ExpectRoute("DELETE", "/api/v1/auth/login-links/redeem", "");
  for (const auto* path : {"", "/", "/api/v1/planes/", "/api/v1/planes//start", "/api/v1/unknown",
                           "/api/v1/planes/a/nested/start", "/api/v1/auth/users/3/"}) {
    ExpectRoute("GET", path, "");
  }
  Expect(RouteTable::Instance().Methods("/api/v1/auth/login-links/redeem") ==
             std::vector<std::string>{"POST"},
         "the exact path must give the methods");
  Expect(RouteTable::Instance().Methods("/api/v1/unknown").empty(),
         "an unknown path has no methods");
}

void TestForwardedPrefix() {
  const std::string office = "/api/v1/planes/{id}/office/{path*}";
  ExpectRoute("GET", "/api/v1/planes/a/office", office, {{"id", "a"}, {"path", ""}});
  ExpectRoute("PUT", "/api/v1/planes/a/office/goals//1/", office,
              {{"id", "a"}, {"path", "/goals//1/"}});
  ExpectRoute("GET", "/api/v1/planes/a/office/stream", "/api/v1/planes/{id}/office/stream",
              {{"id", "a"}});
  // The exact path does not have the method, so the office gets the request.
  ExpectRoute("POST", "/api/v1/planes/a/office/stream", office,
              {{"id", "a"}, {"path", "/stream"}});
}

// A request of the recorded matrix that the API serves must have a route, and
// the API must not refuse the method of a route in the table.
void TestRecordedAnswers() {
  std::size_t requests = 0;
  for (const auto* group : {"auth", "interaction", "keys", "knowledge", "library", "mesh",
                            "nodes", "office", "planes", "system", "training"}) {
    std::ifstream golden(std::string(NAIM_API_ROUTES_GOLDEN_DIR) + "/" + group + ".jsonl");
    Expect(golden.good(), std::string("cannot read the answers of the group ") + group);
    for (std::string line; std::getline(golden, line);) {
      const auto step = nlohmann::json::parse(line);
      if (step.at("step") != "matrix") {
        continue;
      }
      ++requests;
      const auto request = step.at("request").get<std::string>();
      const auto space = request.find(' ');
      const int status = step.at("status");
      const auto match = RouteTable::Instance().Match(
          request.substr(0, space),
          request.substr(space + 1, request.find('?') - space - 1));
      Expect(match || status >= 300, request + " has no route");
      Expect(!match || match->route->method == "*" || status != 405,
             request + " has a route, but the API refuses the method");
    }
  }
  Expect(requests > 1000, "the recorded answers are not complete");
}

}  // namespace

int route_table_tests() {
  TestEachRouteHasOneOwner();
  TestMatch();
  TestForwardedPrefix();
  TestRecordedAnswers();
  std::cout << "route_table_tests passed\n";
  return 0;
}
