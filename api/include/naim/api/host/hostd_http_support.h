#pragma once

#include <map>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/host/host_registry_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

class HostdHttpSupport final {
 public:
  explicit HostdHttpSupport(naim::controller::HostRegistryEventSink host_registry_event_sink);

  // The answer for an error that a handler does not expect: 400 for a body
  // that is not JSON, 409 for a replayed session request, else 500.
  HttpResponse build_failure_response(const HttpRequest& request,
                                      const std::exception& error) const;
  HttpResponse build_json_response(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers) const;
  std::string utc_now_sql_timestamp() const;
  std::string sql_timestamp_after_seconds(int seconds) const;
  std::optional<long long> timestamp_age_seconds(const std::string& value) const;
  const naim::controller::HostRegistryEventSink& host_registry_event_sink() const;

 private:
  naim::controller::HostRegistryEventSink host_registry_event_sink_;
};
