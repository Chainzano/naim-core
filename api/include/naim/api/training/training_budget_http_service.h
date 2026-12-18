#pragma once

#include <optional>
#include <string>

#include "naim/control/infra/service_result.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The HTTP routes of the Training budgets (/api/v1/training/budgets). It reads
// the request, does the transport checks of a budget change (JSON content
// type, same origin) and calls TrainingBudgetService.
class TrainingBudgetHttpService final {
 public:
  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const HttpRequest& request) const;

 private:
  static std::optional<HttpResponse> CheckTransport(const HttpRequest& request);
  static HttpResponse Reply(const ServiceResult& result);
  static HttpResponse Reply(int status_code, const std::string& message);
};

}  // namespace naim::controller
