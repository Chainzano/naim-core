#pragma once

#include <string>

#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// The API of this Controller for a task that uses a local MCP key. The API
// library implements it, because Control does not know the routes.
class LocalController {
 public:
  struct Request {
    int user_id = 0;
    std::string key_id;
    std::string method;
    std::string path;
    std::string body;
  };

  virtual ~LocalController() = default;
  // False until the server of the Controller is ready for requests.
  virtual bool IsReady() const = 0;
  virtual HttpResponse Send(const Request& request) const = 0;
};

}  // namespace naim::controller
