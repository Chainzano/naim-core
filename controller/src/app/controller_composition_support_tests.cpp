#include "app/controller_composition_support.h"

#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

}  // namespace

int controller_composition_support_tests() {
  const auto internal = naim::controller::composition_support::BuildJsonResponse(
      500,
      nlohmann::json{
          {"status", "internal_error"},
          {"message", "database path /secret/controller.sqlite failed"},
          {"details", "sqlite internal details"},
      },
      {});
  const auto internal_payload = nlohmann::json::parse(internal.body);
  Expect(
      internal_payload.at("error").at("message") == "Internal Server Error",
      "HTTP 500 responses must use a generic public message");
  Expect(
      internal.body.find("/secret/controller.sqlite") == std::string::npos &&
          internal.body.find("sqlite internal details") == std::string::npos,
      "HTTP 500 responses must not expose internal exception details");

  const auto bad_request = naim::controller::composition_support::BuildJsonResponse(
      400,
      nlohmann::json{{"status", "bad_request"}, {"message", "field is required"}},
      {});
  Expect(
      nlohmann::json::parse(bad_request.body).at("error").at("message") ==
          "field is required",
      "client-correctable 4xx details should remain visible");
  return 0;
}
