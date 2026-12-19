#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/api/http/route_actions.h"

namespace {

using naim::HttpRequest;
using naim::controller::RouteActions;
using naim::controller::RoutedRequest;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

HttpRequest Request(const std::string& method, const std::string& path) {
  HttpRequest request;
  request.method = method;
  request.path = path;
  return request;
}

void ExpectRefused(std::initializer_list<std::pair<std::string_view, int>> actions,
                   const std::string& message) {
  try {
    RouteActions<int>{actions};
  } catch (const std::logic_error&) {
    return;
  }
  throw std::runtime_error(message);
}

void TestActions() {
  const RouteActions<int> actions{{"models.list", 1}, {"campus.rollouts.control", 2}};
  const auto list = Request("GET", "/api/v1/model-library");
  Expect(*actions.Find(RoutedRequest(list)) == 1, "the route must give its action");

  const auto wrong_method = Request("PUT", "/api/v1/model-library");
  Expect(actions.Find(RoutedRequest(wrong_method)) == nullptr &&
             actions.HasPath(RoutedRequest(wrong_method)),
         "a wrong method has no action, but the handler has the path");
  Expect(*actions.FindPath(RoutedRequest(wrong_method)) == 1,
         "the path must give its action for a wrong method");

  for (const auto* path : {"/api/v1/model-library/", "/api/v1/planes", "/api/v1/unknown"}) {
    const auto other = Request("GET", path);
    Expect(actions.Find(RoutedRequest(other)) == nullptr &&
               !actions.HasPath(RoutedRequest(other)),
           std::string(path) + " is not a path of the handler");
  }

  ExpectRefused({{"models.unknown", 1}}, "a name must be in the route table");
  ExpectRefused({{"models.list", 1}, {"models.list", 2}}, "a route has one action");
}

void TestArguments() {
  const auto http = Request("POST", "/api/v1/campus/rollouts/a%2Fb/pause");
  const RoutedRequest request(http);
  Expect(request.Argument("id") == "a%2Fb" && request.Argument("action") == "pause",
         "the arguments must be as they are in the path");
  const auto wrong_method = Request("GET", "/api/v1/campus/rollouts/a/pause");
  Expect(RoutedRequest(wrong_method).route() == nullptr &&
             RoutedRequest(wrong_method).Argument("id") == "a",
         "a wrong method keeps the arguments of the path");
  try {
    request.Argument("plane");
  } catch (const std::logic_error&) {
    return;
  }
  throw std::runtime_error("an unknown argument must be refused");
}

}  // namespace

int route_actions_tests() {
  TestActions();
  TestArguments();
  std::cout << "route actions tests passed\n";
  return 0;
}
