#pragma once

#include <algorithm>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "naim/api/http/routed_request.h"

namespace naim::controller {

// Routes by the name of an operation or of an exempt route, each with a value.
// It answers a question about a request, for example which check it needs. The
// routes that a handler answers are in RouteActions. A name that is not in the
// route table throws.
template <class Value>
class RouteList {
 public:
  RouteList(std::initializer_list<std::pair<std::string_view, Value>> routes) {
    for (const auto& [name, value] : routes) {
      const auto* route = operations::RouteTable::Instance().Find(name);
      if (route == nullptr || Find(route) != nullptr) {
        throw std::logic_error("unknown or repeated route " + std::string(name));
      }
      routes_.emplace_back(route, value);
    }
  }

  // nullptr: the list does not have the route.
  const Value* Find(const RoutedRequest& request) const { return Find(request.route()); }

  // The value of the path, also for a wrong method. nullptr: the list does not
  // have the path.
  const Value* FindPath(const RoutedRequest& request) const {
    if (const auto* value = Find(request)) {
      return value;
    }
    for (const auto* route : request.path_routes()) {
      if (const auto* value = Find(route)) {
        return value;
      }
    }
    return nullptr;
  }

  // true: the list has the path, possibly with other methods.
  bool HasPath(const RoutedRequest& request) const { return FindPath(request) != nullptr; }

 private:
  const Value* Find(const operations::Route* route) const {
    const auto found = std::ranges::find(routes_, route, &Entry::first);
    return found != routes_.end() ? &found->second : nullptr;
  }

  using Entry = std::pair<const operations::Route*, Value>;
  std::vector<Entry> routes_;
};

}  // namespace naim::controller
