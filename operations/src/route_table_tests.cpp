#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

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
  // The API does not decode a path, so "%2F" does not divide it.
  ExpectRoute("GET", "/api/v1/planes/a%2Fstart", "/api/v1/planes/{id}", {{"id", "a%2Fstart"}});
  ExpectRoute("DELETE", "/api/v1/planes/a%2F..%2Fb", "/api/v1/planes/{id}",
              {{"id", "a%2F..%2Fb"}});
  for (const auto* path : {"", "/", "xapi/v1/planes", "/api/v1/planes/", "/api/v1/planes//start",
                           "/api/v1/unknown", "/api/v1/planes/a/nested/start",
                           "/api/v1/auth/users/3/"}) {
    ExpectRoute("GET", path, "");
  }
  const auto redeem = RouteTable::Instance().RoutesOf("/api/v1/auth/login-links/redeem");
  Expect(redeem.size() == 1 && redeem.front()->method == "POST",
         "the exact path must give the routes");
  Expect(RouteTable::Instance().RoutesOf("/api/v1/unknown").empty(),
         "an unknown path has no routes");
  Expect(RouteTable::Instance().Find("planes.start")->path == "/api/v1/planes/{id}/start" &&
             RouteTable::Instance().Find(ExemptRoutes::All().front().name)->exempt ==
                 &ExemptRoutes::All().front() &&
             RouteTable::Instance().Find("planes.unknown") == nullptr,
         "a name must give its route");
}

// The table finds the route before the API checks the caller.
void TestLongPath() {
  const std::string slashes(60000, '/');
  ExpectRoute("GET", slashes, "");
  ExpectRoute("GET", "/api/v1/planes/a" + slashes, "");
  ExpectRoute("GET", "/api/v1/planes/a/office" + slashes, "/api/v1/planes/{id}/office/{path*}",
              {{"id", "a"}, {"path", slashes}});
}

void TestForwardedPrefix() {
  const std::string office = "/api/v1/planes/{id}/office/{path*}";
  ExpectRoute("GET", "/api/v1/planes/a/office", office, {{"id", "a"}, {"path", ""}});
  ExpectRoute("PUT", "/api/v1/planes/a/office/goals//1/", office,
              {{"id", "a"}, {"path", "/goals//1/"}});
  ExpectRoute("GET", "/api/v1/planes/a/office/x%2Fy%20z/", office,
              {{"id", "a"}, {"path", "/x%2Fy%20z/"}});
  ExpectRoute("GET", "/api/v1/planes/a/office/stream", "/api/v1/planes/{id}/office/stream",
              {{"id", "a"}});
  // The changes of the desired office are not below the prefix of the office.
  ExpectRoute("POST", "/api/v1/planes/a/office-policy/allow",
              "/api/v1/planes/{id}/office-policy/allow", {{"id", "a"}});
  ExpectRoute("PUT", "/api/v1/planes/a/office-workorder", "/api/v1/planes/{id}/office-workorder",
              {{"id", "a"}});
  ExpectRoute("POST", "/api/v1/planes/a/office/policy/allow", office,
              {{"id", "a"}, {"path", "/policy/allow"}});
  // The exact path does not have the method, so the office gets the request.
  ExpectRoute("POST", "/api/v1/planes/a/office/stream", office,
              {{"id", "a"}, {"path", "/stream"}});
}

// operations/routes.json is the table for the tests that are not C++: one route
// on each line.
std::string Exported() {
  std::map<std::pair<std::string, std::string>, std::string> lines;
  for (const auto& route : RouteTable::Instance().Routes()) {
    nlohmann::ordered_json line{{"method", route.method}, {"path", route.path}};
    if (route.exempt != nullptr) {
      line["exempt"] = route.exempt->name;
    } else {
      for (const auto* operation : route.operations) {
        line["operations"].push_back(operation->name);
        for (const auto& field : operation->query) {
          line["query"].push_back(field.name);
        }
      }
    }
    lines[{route.path, route.method}] = line.dump();
  }
  std::string text;
  for (const auto& [key, line] : lines) {
    text += (text.empty() ? "[\n" : ",\n") + line;
  }
  return text + "\n]\n";
}

void TestExportedTable() {
  const std::string path = NAIM_API_ROUTES_FILE;
  const auto expected = Exported();
  if (std::getenv("NAIM_UPDATE_ROUTES_FILE") != nullptr) {
    std::ofstream(path, std::ios::binary) << expected;
  }
  std::ifstream file(path, std::ios::binary);
  const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  Expect(text == expected,
         "operations/routes.json is not the route table. Run naim-tests route_table_tests with "
         "NAIM_UPDATE_ROUTES_FILE=1 and commit the file.");
}

// Gives each request of the recorded matrix to the check.
void ForEachRecordedAnswer(
    const std::function<void(const nlohmann::json&, const std::string&, const std::string&)>&
        check) {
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
      check(step, request.substr(0, space),
            request.substr(space + 1, request.find('?') - space - 1));
    }
  }
  Expect(requests > 9000, "the recorded answers are not complete");
}

// A request that a handler answers must have a route, and the API must not
// refuse the method of a route in the table.
void TestRecordedAnswers() {
  ForEachRecordedAnswer([](const auto& step, const auto& method, const auto& path) {
    const int status = step.at("status");
    const bool refused = status == 401 || status == 403 || status == 404 || status == 405;
    // A handler checks other data before it refuses these requests. They never
    // have a result: a wrong method, no app name, an extra part, no executor id.
    const bool malformed = path.contains("/subjects/memory") || path.ends_with("/apps") ||
                           path.contains("/nested/") || path == "/api/v1/training/executors";
    const auto match = RouteTable::Instance().Match(method, path);
    Expect(match || refused || (malformed && status >= 400),
           method + " " + path + " has no route");
    Expect(!match || match->route->method == "*" || status != 405,
           method + " " + path + " has a route, but the API refuses the method");
  });
}

// The answers for access keys must agree with the scopes of the operations.
void TestRecordedKeyAccess() {
  // The scopes of the keys in tests/api_routes/controller_fixture.py.
  const std::map<std::string, std::set<std::string>> keys{
      {"reader-key", {"controller:read"}},
      {"plane-key", {"plane:access"}},
      {"writer-key",
       {"controller:read", "model-library:write", "planes:write", "training:write", "hostd:write",
        "knowledge:read", "knowledge:write", "knowledge:delete", "skills:write", "plane:access"}},
  };
  std::size_t opened = 0;
  std::size_t closed = 0;
  ForEachRecordedAnswer([&](const auto& step, const auto& method, const auto& path) {
    const auto key = keys.find(step.at("caller").template get<std::string>());
    const auto match = RouteTable::Instance().Match(method, path);
    // Below a forwarded prefix the scope depends on the rest of the path.
    if (key == keys.end() || !match || match->route->exempt || match->route->method == "*") {
      return;
    }
    const int status = step.at("status");
    const auto& operation = *match->route->operations.front();
    const auto has = [&](const std::string& scope) {
      return scope == "*" || key->second.contains(scope);
    };
    if (std::ranges::none_of(operation.scopes, has)) {
      // A run that the caller cannot see gives 404.
      Expect(status == 401 || status == 403 || status == 404,
             operation.name + " does not name the scope that opened it for " + key->first);
      ++closed;
    } else if (std::ranges::all_of(operation.scopes, has)) {
      Expect(status != 401 && status != 403,
             operation.name + " names a scope that does not open it for " + key->first);
      ++opened;
    }
  });
  Expect(opened > 50 && closed > 50, "the recorded answers do not check the scopes");
}

}  // namespace

int route_table_tests() {
  TestEachRouteHasOneOwner();
  TestMatch();
  TestForwardedPrefix();
  TestLongPath();
  TestExportedTable();
  TestRecordedAnswers();
  TestRecordedKeyAccess();
  std::cout << "route_table_tests passed\n";
  return 0;
}
