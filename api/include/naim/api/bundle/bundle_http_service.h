#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/http/routed_request.h"
#include "naim/control/bundle/bundle_cli_service_interface.h"
#include "naim/control/infra/controller_action.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

class BundleHttpService {
 public:
  BundleHttpService(
      const naim::controller::IBundleCliService& bundle_cli_service,
      naim::controller::ControllerRequestSupport request_support = {});

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;

 private:
  using Action = naim::controller::ControllerActionResult (BundleHttpService::*)(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const std::string& bundle_dir,
      const HttpRequest& request) const;

  naim::controller::ControllerActionResult Validate(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const std::string& bundle_dir,
      const HttpRequest& request) const;
  naim::controller::ControllerActionResult Preview(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const std::string& bundle_dir,
      const HttpRequest& request) const;
  naim::controller::ControllerActionResult Plan(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const std::string& bundle_dir,
      const HttpRequest& request) const;
  naim::controller::ControllerActionResult PlanHostOps(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const std::string& bundle_dir,
      const HttpRequest& request) const;
  naim::controller::ControllerActionResult Import(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const std::string& bundle_dir,
      const HttpRequest& request) const;
  naim::controller::ControllerActionResult Apply(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const std::string& bundle_dir,
      const HttpRequest& request) const;

  HttpResponse BuildJsonResponse(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers = {}) const;

  std::optional<std::string> FindQueryString(
      const HttpRequest& request,
      const std::string& key) const;

  const naim::controller::IBundleCliService& bundle_cli_service_;
  naim::controller::ControllerRequestSupport request_support_;
};

}  // namespace naim::controller
