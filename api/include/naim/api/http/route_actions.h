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

// The routes of a handler: the name of an operation or of an exempt route, and
// the action that answers it. A name that is not in the route table throws.
template <class Action>
class RouteActions final {
 public:
  RouteActions(std::initializer_list<std::pair<std::string_view, Action>> actions) {
    for (const auto& [name, action] : actions) {
      const auto* route = operations::RouteTable::Instance().Find(name);
      if (route == nullptr || Find(route) != nullptr) {
        throw std::logic_error("unknown or repeated route " + std::string(name));
      }
      actions_.emplace_back(route, action);
    }
  }

  // nullptr: this handler does not have the route.
  const Action* Find(const RoutedRequest& request) const { return Find(request.route()); }

  // true: this handler has the path, possibly with other methods.
  bool HasPath(const RoutedRequest& request) const {
    return std::ranges::any_of(request.path_routes(),
                               [&](const auto* route) { return Find(route) != nullptr; });
  }

 private:
  const Action* Find(const operations::Route* route) const {
    const auto found = std::ranges::find(actions_, route, &Entry::first);
    return found != actions_.end() ? &found->second : nullptr;
  }

  using Entry = std::pair<const operations::Route*, Action>;
  std::vector<Entry> actions_;
};

}  // namespace naim::controller
