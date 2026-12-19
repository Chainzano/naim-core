#include "naim/operations/route_table.h"

#include <algorithm>

#include "naim/operations/exempt_routes.h"
#include "naim/operations/operation_registry.h"

namespace naim::operations {

namespace {

constexpr std::string_view kRest = "{path*}";
constexpr std::string_view kAllMethods = "*";

}  // namespace

const RouteTable& RouteTable::Instance() {
  static const RouteTable table;
  return table;
}

RouteTable::RouteTable() {
  for (const auto& operation : OperationRegistry::All()) {
    RouteOf(operation.method, operation.path).operations.push_back(&operation);
  }
  for (const auto& exempt : ExemptRoutes::All()) {
    RouteOf(exempt.method, exempt.path).exempt = &exempt;
  }
  for (const auto& route : routes_) {
    const auto parts = Split(route.path, route.path.size());
    patterns_.emplace_back(parts.begin(), parts.end());
    longest_pattern_ = std::max(longest_pattern_, parts.size());
  }
}

const std::vector<Route>& RouteTable::Routes() const { return routes_; }

std::optional<RouteMatch> RouteTable::Match(std::string_view method,
                                            std::string_view path) const {
  const auto* route = ForMethod(RoutesOf(path), method);
  return route ? std::optional(RouteMatch{route, Arguments(route->path, path)}) : std::nullopt;
}

const Route* RouteTable::ForMethod(const std::vector<const Route*>& routes,
                                   std::string_view method) {
  const auto found = std::ranges::find_if(routes, [&](const auto* route) {
    return route->method == method || route->method == kAllMethods;
  });
  return found != routes.end() ? *found : nullptr;
}

const Route* RouteTable::Find(std::string_view name) const {
  const auto found = std::ranges::find_if(routes_, [&](const Route& route) {
    return (route.exempt && route.exempt->name == name) ||
           std::ranges::any_of(route.operations, [&](const auto* operation) {
             return operation->name == name;
           });
  });
  return found != routes_.end() ? &*found : nullptr;
}

std::vector<const Route*> RouteTable::RoutesOf(std::string_view path) const {
  std::vector<const Route*> exact;
  std::vector<const Route*> forwarded;
  std::string exact_rank;
  std::string forwarded_rank;
  if (!path.starts_with('/')) {
    return exact;
  }
  const auto parts = Split(path, longest_pattern_ + 1);
  for (std::size_t index = 0; index < routes_.size(); ++index) {
    const auto& route = routes_[index];
    const auto rank = Rank(patterns_[index], parts);
    if (!rank) {
      continue;
    }
    const bool is_forwarded = route.path.ends_with(kRest);
    auto& routes = is_forwarded ? forwarded : exact;
    auto& best = is_forwarded ? forwarded_rank : exact_rank;
    if (routes.empty() || *rank > best) {
      routes.clear();
      best = *rank;
    }
    if (*rank == best) {
      routes.push_back(&route);
    }
  }
  exact.insert(exact.end(), forwarded.begin(), forwarded.end());
  return exact;
}

Route& RouteTable::RouteOf(const std::string& method, const std::string& path) {
  const auto found = std::ranges::find_if(routes_, [&](const Route& route) {
    return route.method == method && route.path == path;
  });
  return found != routes_.end() ? *found
                                : routes_.emplace_back(Route{.method = method, .path = path});
}

std::vector<std::string_view> RouteTable::Split(std::string_view path, std::size_t limit) {
  std::vector<std::string_view> parts;
  for (std::size_t start = 1; start <= path.size() && parts.size() < limit;) {
    const auto end = std::min(path.find('/', start), path.size());
    parts.push_back(path.substr(start, end - start));
    start = end + 1;
  }
  return parts;
}

std::optional<std::string> RouteTable::Rank(const std::vector<std::string>& expected,
                                            const std::vector<std::string_view>& parts) {
  std::string rank;
  for (std::size_t index = 0; index < expected.size(); ++index) {
    if (expected[index] == kRest) {
      return rank + '1';
    }
    if (index >= parts.size()) {
      return std::nullopt;
    }
    if (expected[index].starts_with('{')) {
      if (parts[index].empty()) {
        return std::nullopt;
      }
      rank += '2';
    } else if (expected[index] == parts[index]) {
      rank += '3';
    } else {
      return std::nullopt;
    }
  }
  return parts.size() == expected.size() ? std::optional(rank) : std::nullopt;
}

std::map<std::string, std::string> RouteTable::Arguments(std::string_view pattern,
                                                         std::string_view path) {
  std::map<std::string, std::string> arguments;
  const auto expected = Split(pattern, pattern.size());
  const auto parts = Split(path, expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    if (expected[index] == kRest) {
      arguments["path"] =
          index < parts.size() ? path.substr(parts[index].data() - path.data() - 1) : "";
    } else if (expected[index].starts_with('{')) {
      arguments.emplace(expected[index].substr(1, expected[index].size() - 2), parts[index]);
    }
  }
  return arguments;
}

}  // namespace naim::operations
