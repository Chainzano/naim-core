#include "naim/api/http/routed_request.h"

#include <stdexcept>

namespace naim::controller {

RoutedRequest::RoutedRequest(const HttpRequest& request)
    : request_(request),
      path_routes_(operations::RouteTable::Instance().RoutesOf(request.path)),
      route_(operations::RouteTable::ForMethod(path_routes_, request.method)) {
  if (!path_routes_.empty()) {
    const auto* route = route_ != nullptr ? route_ : path_routes_.front();
    arguments_ = operations::RouteTable::Arguments(route->path, request.path);
  }
}

const HttpRequest& RoutedRequest::http() const { return request_; }

const operations::Route* RoutedRequest::route() const { return route_; }

const std::vector<const operations::Route*>& RoutedRequest::path_routes() const {
  return path_routes_;
}

const std::map<std::string, std::string>& RoutedRequest::arguments() const {
  return arguments_;
}

const std::string& RoutedRequest::Argument(const std::string& name) const {
  const auto found = arguments_.find(name);
  if (found == arguments_.end()) {
    throw std::logic_error("the route has no argument " + name);
  }
  return found->second;
}

}  // namespace naim::controller
