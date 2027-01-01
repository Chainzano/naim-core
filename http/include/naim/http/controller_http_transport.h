#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "naim/http/controller_endpoint_target.h"
#include "naim/http/controller_http_types.h"
#include "naim/http/interaction_streaming_upstream_connection.h"
#include "naim/http/interaction_upstream_http_error.h"

namespace naim {

class ControllerTransportError final : public std::runtime_error {
public:
  explicit ControllerTransportError(const std::string& message, bool may_have_started = true)
      : std::runtime_error(message), may_have_started_(may_have_started) {}
  bool MayHaveStarted() const { return may_have_started_; }

private:
  bool may_have_started_;
};

struct HttpResponse {
  int status_code = 200;
  std::string content_type = "application/json";
  std::string body;
  std::map<std::string, std::string> headers;
};

naim::controller::ControllerEndpointTarget ParseControllerEndpointTarget(
    const std::string& raw_target);

HttpResponse ParseHttpResponse(const std::string& response_text);

std::optional<std::string> FindHttpHeaderValue(
    const std::string& header_text,
    const std::string& header_name);

HttpResponse SendControllerHttpRequest(
    const naim::controller::ControllerEndpointTarget &target,
    const std::string &method, const std::string &path_and_query,
    const std::string &body = "",
    const std::vector<std::pair<std::string, std::string>> &headers = {},
    int timeout_ms = 0);

struct ControllerHttpBufferPolicy {
  bool check_client_cancellation = false;
  std::size_t max_response_bytes = 0;
};

HttpResponse SendControllerHttpRequest(
    const naim::controller::ControllerEndpointTarget& target,
    const std::string& method, const std::string& path_and_query,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    int timeout_ms, const ControllerHttpBufferPolicy& policy);

naim::controller::InteractionStreamingUpstreamConnection
OpenInteractionStreamRequest(
    const naim::controller::ControllerEndpointTarget& target,
    const std::string& request_id,
    const std::string& body,
    const std::string& path_and_query = "/v1/chat/completions",
    const std::vector<std::pair<std::string, std::string>>& headers = {});

}  // namespace naim
