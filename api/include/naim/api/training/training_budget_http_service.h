#pragma once

#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/http/public_address.h"

namespace naim::controller {

// The HTTP routes of the Training budgets (/api/v1/training/budgets). It reads
// the request, does the transport checks of a budget change (JSON content
// type, same origin) and calls TrainingBudgetService.
class TrainingBudgetHttpService final {
 public:
  explicit TrainingBudgetHttpService(const SignInSettings& sign_in) : address_(sign_in) {}

  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const RoutedRequest& request) const;

 private:
  std::optional<HttpResponse> CheckTransport(const HttpRequest& request) const;

  PublicAddress address_;
};

}  // namespace naim::controller
