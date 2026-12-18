#pragma once

#include <memory>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/read_model/read_model_http_support.h"
#include "naim/control/campus/campus_service.h"
#include "naim/control/read_model/read_model_service.h"
#include "naim/control/scheduler/scheduler_view_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

class ReadModelHttpService {
 public:
  explicit ReadModelHttpService(ReadModelHttpSupport support);

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const HttpRequest& request) const;

 private:
  HttpResponse HandleCampus(const std::string& db_path, const HttpRequest& request) const;

  ReadModelHttpSupport support_;
  // Keeps the revisions of the campus entries between requests.
  std::unique_ptr<naim::controller::CampusService> campus_service_;
};
