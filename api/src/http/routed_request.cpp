#include "naim/api/http/routed_request.h"

#include <stdexcept>

namespace naim::controller {

RoutedRequest::RoutedRequest(const HttpRequest& request)
    : request_(request),
      match_(operations::RouteTable::Instance().Match(request.method, request.path)),
      path_routes_(operations::RouteTable::Instance().RoutesOf(request.path)) {}

const HttpRequest& RoutedRequest::http() const { return request_; }

const operations::Route* RoutedRequest::route() const {
  return match_ ? match_->route : nullptr;
}

const std::vector<const operations::Route*>& RoutedRequest::path_routes() const {
  return path_routes_;
}

const std::string& RoutedRequest::Argument(const std::string& name) const {
  if (!match_ || !match_->arguments.contains(name)) {
    throw std::logic_error("the route has no argument " + name);
  }
  return match_->arguments.at(name);
}

}  // namespace naim::controller
