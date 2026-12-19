#include "naim/api/host/hostd_http_support.h"

#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/http/http_message_support.h"
#include "naim/http/invalid_json_body.h"

namespace naim::controller {

HostdHttpSupport::HostdHttpSupport(
    naim::controller::HostRegistryEventSink host_registry_event_sink,
    const ControlSettings& settings, TelemetryLiveStore& telemetry)
    : host_registry_event_sink_(std::move(host_registry_event_sink)),
      settings_(settings),
      telemetry_(telemetry) {}

HttpResponse HostdHttpSupport::build_json_response(
    int status_code,
    const nlohmann::json& payload,
    const std::map<std::string, std::string>& headers) const {
  // A resumed session can race another client for the same host. Keep the
  // rejection recoverable; the generic HTTP 500 response hides its cause.
  if (status_code == 500 &&
      payload.value("message", std::string{}) ==
          "stale or replayed host session request") {
    return naim::controller::HttpMessageSupport::BuildJsonResponse(
        409, payload, headers);
  }
  return naim::controller::HttpMessageSupport::BuildJsonResponse(
      status_code,
      payload,
      headers);
}

HttpResponse HostdHttpSupport::build_failure_response(
    const HttpRequest& request,
    const std::exception& error) const {
  if (dynamic_cast<const naim::controller::InvalidJsonBody*>(&error) != nullptr) {
    return naim::controller::HttpMessageSupport::BuildFailureResponse(request, error);
  }
  return build_json_response(500,
                             {{"status", "internal_error"},
                              {"message", error.what()},
                              {"path", request.path}},
                             {});
}

std::string HostdHttpSupport::utc_now_sql_timestamp() const {
  return naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
}

std::string HostdHttpSupport::sql_timestamp_after_seconds(int seconds) const {
  return naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(seconds);
}

const naim::controller::HostRegistryEventSink& HostdHttpSupport::host_registry_event_sink() const {
  return host_registry_event_sink_;
}

}  // namespace naim::controller
