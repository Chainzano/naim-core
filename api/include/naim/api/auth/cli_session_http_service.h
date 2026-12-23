#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "naim/api/auth/auth_http_support.h"
#include "naim/api/http/routed_request.h"
#include "naim/control/infra/service_result.h"
#include "naim/http/controller_http_types.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// SSH sign-in creates a personal session with the rights of its user.
class CliSessionHttpService final {
 public:
  explicit CliSessionHttpService(const AuthHttpSupport& support);

  // nullopt: the route is not for the sign-in of naim-cli.
  std::optional<HttpResponse> HandleRequest(const std::string& db_path,
                                            const naim::controller::RoutedRequest& routed) const;

 private:
  using Action = HttpResponse (CliSessionHttpService::*)(naim::ControllerStore& store,
                                                         const HttpRequest& request) const;

  HttpResponse Begin(naim::ControllerStore& store, const HttpRequest& request) const;
  HttpResponse Finish(naim::ControllerStore& store, const HttpRequest& request) const;
  HttpResponse Challenge(naim::ControllerStore& store, const HttpRequest& request) const;
  HttpResponse Verify(naim::ControllerStore& store, const HttpRequest& request) const;
  HttpResponse Answer(const naim::controller::ServiceResult& result) const;
  HttpResponse Respond(int status, const nlohmann::json& payload) const;
  HttpResponse Refuse(int status, const std::string& code, const std::string& message) const;

  const AuthHttpSupport& support_;
};

}  // namespace naim::controller
