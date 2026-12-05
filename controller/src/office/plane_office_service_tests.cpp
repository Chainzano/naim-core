#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "office/plane_office_service.h"

namespace {

using naim::controller::PlaneOfficeService;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void UpstreamPaths() {
  Expect(PlaneOfficeService::BuildUpstreamPath("", {}) == "/v1/office",
         "an empty suffix must read the office state");
  Expect(PlaneOfficeService::BuildUpstreamPath("/", {}) == "/v1/office",
         "a slash suffix must read the office state");
  Expect(PlaneOfficeService::BuildUpstreamPath("/goals/12/answer", {}) ==
             "/v1/office/goals/12/answer",
         "the suffix must follow /v1/office");
  Expect(PlaneOfficeService::BuildUpstreamPath(
             "/events", {{"after", "41"}, {"wait_ms", "20000"}, {"limit", "50"}}) ==
             "/v1/office/events?after=41&limit=50&wait_ms=20000",
         "the office query parameters must go to the office");
  Expect(PlaneOfficeService::BuildUpstreamPath(
             "/events", {{"after", "41"}, {"wait_ms", "20000"}}, false) ==
             "/v1/office/events?after=41",
         "a request through hostd must not hold the event stream");
  for (const auto& suffix : {"goals", "/goals/../../health", "//goals", "/goals?x=1",
                             "/goals%2F1"}) {
    Expect(!PlaneOfficeService::BuildUpstreamPath(suffix, {}).has_value(),
           std::string("an unsafe suffix must be refused: ") + suffix);
  }
  Expect(!PlaneOfficeService::BuildUpstreamPath("/events", {{"token", "x"}}).has_value(),
         "an unknown query parameter must be refused");
  Expect(!PlaneOfficeService::BuildUpstreamPath("/actions", {{"state", "a&b=c"}}).has_value(),
         "a query value with separators must be refused");
}

void ProxyErrors() {
  const auto db_path =
      (std::filesystem::temp_directory_path() / "naim-plane-office-service-tests.sqlite").string();
  std::filesystem::remove(db_path);
  HttpRequest request;
  request.method = "DELETE";
  auto response = PlaneOfficeService().Proxy(db_path, "alpha", request, "/goals/1");
  Expect(response.status_code == 405, "the office proxy must accept only GET and POST");
  request.method = "GET";
  response = PlaneOfficeService().Proxy(db_path, "alpha", request, "/../health");
  Expect(response.status_code == 400, "the office proxy must refuse an unsafe path");
  response = PlaneOfficeService().Proxy(db_path, "alpha", request, "");
  Expect(response.status_code == 404 &&
             nlohmann::json::parse(response.body).at("error").at("code") == "plane_not_found",
         "the office proxy must report an unknown plane");
  std::filesystem::remove(db_path);
}

}  // namespace

int plane_office_service_tests() {
  UpstreamPaths();
  ProxyErrors();
  std::cout << "Plane office service: upstream paths and proxy errors passed\n";
  return 0;
}
