#pragma once

#include <map>
#include <string>
#include <vector>

#include "naim/http/controller_http_types.h"
#include "naim/operations/route_table.h"

namespace naim::controller {

// An HTTP request and its route in the route table. The HTTP request must live
// longer than this object.
class RoutedRequest final {
 public:
  explicit RoutedRequest(const HttpRequest& request);
  explicit RoutedRequest(HttpRequest&&) = delete;

  const HttpRequest& http() const;
  // nullptr: the API does not have this method and path.
  const operations::Route* route() const;
  // The routes of the path for all methods.
  const std::vector<const operations::Route*>& path_routes() const;
  // An argument of the path as it is in the request, for example "id". A known
  // path has its arguments also with a wrong method.
  const std::string& Argument(const std::string& name) const;
  const std::map<std::string, std::string>& arguments() const;

 private:
  const HttpRequest& request_;
  std::vector<const operations::Route*> path_routes_;
  const operations::Route* route_;
  std::map<std::string, std::string> arguments_;
};

}  // namespace naim::controller
