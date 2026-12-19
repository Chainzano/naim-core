#pragma once

#include <functional>

#include "naim/control/delegation/local_controller.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Sends the request of a task to the routes of this Controller, as the MCP key
// of the local executor.
class ControllerApiClient final : public LocalController {
 public:
  using Handler = std::function<HttpResponse(const HttpRequest&)>;

  void SetHandler(Handler handler);
  bool IsReady() const override;
  HttpResponse Send(const Request& request) const override;

 private:
  Handler handler_;
};

}  // namespace naim::controller
