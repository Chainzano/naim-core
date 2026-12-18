#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>

namespace naim::controller {

// One row of the access key table for the controller REST API. A request
// matches the first row with its method class and path prefix. The scope is
// the access key scope that the route needs. An empty scope means that no
// access key can call the route; only a browser session can.
struct ControllerRouteScope {
  bool read;  // true: GET and HEAD; false: all other methods.
  std::string_view path_prefix;
  std::string_view scope;
};

// Plane interaction routes (/api/v1/planes/<name>/interaction, skills,
// webgateway, voice, apps, knowledge-vault) do not use this table. They need
// a browser session or a key with plane:access. Authentication routes
// (/api/v1/auth/) and node agent routes (/api/v1/hostd/ except the operator
// routes) have their own checks.
inline constexpr std::array kControllerRouteScopes{
    ControllerRouteScope{true, "/api/v1/", "controller:read"},
    // Training peer, runtime and credential routes are for other
    // controllers and administrators only.
    ControllerRouteScope{false, "/api/v1/training/executors", ""},
    ControllerRouteScope{false, "/api/v1/training/peers", ""},
    ControllerRouteScope{false, "/api/v1/training/runtime", ""},
    ControllerRouteScope{false, "/api/v1/training/credentials", ""},
    ControllerRouteScope{false, "/api/v1/training", "training:write"},
    ControllerRouteScope{false, "/api/v1/model-library", "model-library:write"},
    ControllerRouteScope{false, "/api/v1/planes", "planes:write"},
    ControllerRouteScope{false, "/api/v1/skills-factory", "skills:write"},
    ControllerRouteScope{false, "/api/v1/hostd/hosts", "hostd:write"},
};

inline std::optional<std::string>
RequiredControllerServiceScope(std::string_view method, std::string_view path) {
  const bool read = method == "GET" || method == "HEAD";
  for (const auto &route : kControllerRouteScopes) {
    if (route.read == read && path.starts_with(route.path_prefix)) {
      return route.scope.empty() ? std::nullopt
                                 : std::optional<std::string>(route.scope);
    }
  }
  return std::nullopt;
}

}  // namespace naim::controller
