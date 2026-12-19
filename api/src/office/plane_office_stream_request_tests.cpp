#include "naim/api/office/plane_office_stream_request.h"

#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

namespace {

using naim::HttpRequest;
using naim::controller::PlaneOfficeStreamRequest;
using naim::controller::RoutedRequest;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

}  // namespace

int plane_office_stream_request_tests() {
  HttpRequest request;
  request.method = "GET";
  request.path = "/api/v1/planes/sampleapp-demo/office/stream";
  Expect(PlaneOfficeStreamRequest::PlaneName(RoutedRequest(request)) ==
             std::optional<std::string>("sampleapp-demo"),
         "the stream must find its plane");
  for (const auto* path : {"/api/v1/planes//office/stream", "/api/v1/planes/a/b/office/stream",
                           "/api/v1/planes/sampleapp-demo/office", "/api/v1/planes/office/stream"}) {
    request.path = path;
    Expect(!PlaneOfficeStreamRequest::PlaneName(RoutedRequest(request)).has_value(),
           std::string("an other path is not an office stream: ") + path);
  }
  request.path = "/api/v1/planes/sampleapp-demo/office/stream";
  request.method = "POST";
  Expect(!PlaneOfficeStreamRequest::PlaneName(RoutedRequest(request)).has_value(),
         "the stream is only GET");

  request.method = "GET";
  Expect(PlaneOfficeStreamRequest::StartAfter(request) == std::optional<std::int64_t>(0),
         "a new client starts at the first event");
  request.headers["last-event-id"] = "41";
  Expect(PlaneOfficeStreamRequest::StartAfter(request) == std::optional<std::int64_t>(41),
         "a client continues after Last-Event-ID");
  request.query_params["after"] = "7";
  Expect(PlaneOfficeStreamRequest::StartAfter(request) == std::optional<std::int64_t>(7),
         "the after parameter comes before Last-Event-ID");
  request.query_params["after"] = "-1";
  Expect(!PlaneOfficeStreamRequest::StartAfter(request).has_value(),
         "after must be a whole number");
  std::cout << "Plane office stream request: plane name and start sequence passed\n";
  return 0;
}
