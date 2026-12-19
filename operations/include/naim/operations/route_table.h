#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "naim/operations/route_match.h"

namespace naim::operations {

// All routes of the HTTP API: the routes of the operations and the exempt
// routes. The table finds the route of a request. It does not check access.
class RouteTable final {
 public:
  static const RouteTable& Instance();

  const std::vector<Route>& Routes() const;
  // The route of a request. The most exact path wins for all methods: DELETE
  // "/login-links/redeem" is not DELETE "/login-links/{id}". Only a forwarded
  // prefix takes a method that the exact path does not have. nullopt: no route.
  std::optional<RouteMatch> Match(std::string_view method, std::string_view path) const;
  // The routes of a path: those of the most exact path, then those of a
  // forwarded prefix. Empty: the API does not have the path.
  std::vector<const Route*> RoutesOf(std::string_view path) const;
  // The route for a method from the routes of a path. nullptr: wrong method.
  static const Route* ForMethod(const std::vector<const Route*>& routes, std::string_view method);
  // The arguments that the path of a request has for the path of its route.
  static std::map<std::string, std::string> Arguments(std::string_view pattern,
                                                      std::string_view path);
  // The route of an operation or of an exempt route. nullptr: unknown name.
  const Route* Find(std::string_view name) const;

 private:
  RouteTable();

  Route& RouteOf(const std::string& method, const std::string& path);
  // The parts of a path, but not more than the limit: a request can have a path
  // with many thousand parts.
  static std::vector<std::string_view> Split(std::string_view path, std::size_t limit);
  // How exact the pattern matches, one digit for each part of the path: 3 for
  // a fixed part, 2 for an argument, 1 for the rest. nullopt: no match.
  static std::optional<std::string> Rank(const std::vector<std::string>& pattern,
                                         const std::vector<std::string_view>& path);

  std::vector<Route> routes_;
  // The parts of the path of each route in routes_.
  std::vector<std::vector<std::string>> patterns_;
  std::size_t longest_pattern_ = 0;
};

}  // namespace naim::operations
