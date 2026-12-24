#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/http/routed_request.h"
#include "naim/api/read_model/read_model_http_support.h"
#include "naim/control/campus/campus_service.h"
#include "naim/control/read_model/read_model_service.h"
#include "naim/control/scheduler/scheduler_view_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

class ReadModelHttpService {
 public:
  explicit ReadModelHttpService(ReadModelHttpSupport support);

  // Forwards the leader-election provider to the campus read model so the
  // /api/v1/campus payload can report the elected network leader.
  void SetCampusNetworkLeaderProvider(
      std::function<std::optional<std::string>()> provider) {
    campus_service_->SetNetworkLeaderProvider(std::move(provider));
  }

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const naim::controller::RoutedRequest& request) const;

 private:
  using Action = HttpResponse (ReadModelHttpService::*)(const std::string& db_path,
                                                        const HttpRequest& request) const;

  HttpResponse Campus(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse HostAssignments(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse HostObservations(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse TelemetrySnapshot(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse TelemetryHealth(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse TelemetryMetrics(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse HostHealth(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse DiskState(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse RolloutActions(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse RebalancePlan(const std::string& db_path, const HttpRequest& request) const;
  HttpResponse Events(const std::string& db_path, const HttpRequest& request) const;

  const naim::controller::ReadModelService& ReadModel() const;
  const SchedulerViewService& SchedulerView() const;

  ReadModelHttpSupport support_;
  // Keeps the revisions of the campus entries between requests.
  std::unique_ptr<naim::controller::CampusService> campus_service_;
};

}  // namespace naim::controller
