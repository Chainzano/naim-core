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

// Plane interaction routes (/api/v1/planes/<name>/interaction, skill reads,
// webgateway, voice, apps, knowledge-vault) do not use this table. They need
// a browser session or a key with plane:access. Node agent routes
// (/api/v1/hostd/ except the operator routes) have their own checks.
inline constexpr std::array kControllerRouteScopes{
    ControllerRouteScope{true, "/api/v1/", "controller:read"},
    // Training executor, runtime, credential and operator routes are for
    // administrators only.
    ControllerRouteScope{false, "/api/v1/training/executors", ""},
    ControllerRouteScope{false, "/api/v1/training/runtime", ""},
    ControllerRouteScope{false, "/api/v1/training/credentials", ""},
    ControllerRouteScope{false, "/api/v1/training/operators", ""},
    ControllerRouteScope{false, "/api/v1/training", "training:write"},
    ControllerRouteScope{false, "/api/v1/model-library", "model-library:write"},
    ControllerRouteScope{false, "/api/v1/planes", "planes:write"},
    ControllerRouteScope{false, "/api/v1/plane-editor", "planes:write"},
    ControllerRouteScope{false, "/api/v1/skills-factory", "skills:write"},
    ControllerRouteScope{false, "/api/v1/hostd/hosts", "hostd:write"},
};

// The routes of these prefixes check the caller themselves and do not accept an
// access key. An unknown path there must give a key the same 401, so that the
// answer does not show which routes exist.
inline constexpr std::array<std::string_view, 3> kSessionOnlyPrefixes{
    "/api/v1/auth/",
    "/api/v1/delegation",
    "/api/v1/me/",
};

inline bool IsSessionOnlyPath(std::string_view path) {
  for (const auto prefix : kSessionOnlyPrefixes) {
    if (path.starts_with(prefix)) {
      return true;
    }
  }
  return false;
}

// The changes that a training operator can make without the administrator role.
inline bool IsTrainingOperatorPath(std::string_view path) {
  if (!path.starts_with("/api/v1/training/")) {
    return false;
  }
  for (const std::string_view prefix :
       {"/api/v1/training/executors", "/api/v1/training/controller-links",
        "/api/v1/training/runtime", "/api/v1/training/credentials",
        "/api/v1/training/operators"}) {
    if (path.starts_with(prefix)) {
      return false;
    }
  }
  return true;
}

inline std::optional<std::string>
RequiredControllerServiceScope(std::string_view method, std::string_view path) {
  if (IsSessionOnlyPath(path)) {
    return std::nullopt;
  }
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
