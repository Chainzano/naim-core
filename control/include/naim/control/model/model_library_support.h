#pragma once

#include <map>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_request_support.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

class ModelLibrarySupport final {
 public:
  explicit ModelLibrarySupport(
      const naim::controller::ControllerRequestSupport& request_support);

  HttpResponse build_json_response(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers) const;
  nlohmann::json parse_json_request_body(const HttpRequest& request) const;
  std::optional<std::string> find_query_string(
      const HttpRequest& request,
      const std::string& key) const;
  std::string utc_now_sql_timestamp() const;

 private:
  const naim::controller::ControllerRequestSupport& request_support_;
};
