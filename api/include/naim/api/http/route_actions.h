#pragma once

#include "naim/api/http/route_list.h"

namespace naim::controller {

// The routes that a handler answers, each with its action. Each route of the
// table is in one RouteActions of the API: tests/api_routes/route_handler_tests.py
// checks this.
template <class Action>
class RouteActions final : public RouteList<Action> {
 public:
  using RouteList<Action>::RouteList;
};

}  // namespace naim::controller
