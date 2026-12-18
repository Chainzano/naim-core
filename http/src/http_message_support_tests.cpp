#include "naim/http/http_message_support.h"

#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace {

void Expect(bool condition, const std::string &message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

} // namespace

int http_message_support_tests() {
  std::ostringstream captured_errors;
  auto *original_error_buffer = std::cerr.rdbuf(captured_errors.rdbuf());
  const auto internal =
      naim::controller::HttpMessageSupport::BuildJsonResponse(
          500,
          nlohmann::json{
              {"status", "internal_error"},
              {"message", "database path /secret/controller.sqlite failed"},
              {"details", "sqlite internal details"},
          },
          {});
  std::cerr.rdbuf(original_error_buffer);
  const auto internal_payload = nlohmann::json::parse(internal.body);
  Expect(internal_payload.at("error").at("message") == "Internal Server Error",
         "HTTP 500 responses must use a generic public message");
  Expect(internal.body.find("/secret/controller.sqlite") == std::string::npos &&
             internal.body.find("sqlite internal details") == std::string::npos,
         "HTTP 500 responses must not expose internal exception details");
  Expect(captured_errors.str().find(
             "database path /secret/controller.sqlite failed") !=
             std::string::npos,
         "internal logs must retain the private server error detail");

  captured_errors.str("");
  captured_errors.clear();
  original_error_buffer = std::cerr.rdbuf(captured_errors.rdbuf());
  const auto nested_internal =
      naim::controller::HttpMessageSupport::BuildJsonResponse(
          502,
          nlohmann::json{
              {"status", "error"},
              {"error",
               {{"code", "upstream_invalid_response"},
                {"message", "execute_session: upstream response failed"}}},
          },
          {});
  std::cerr.rdbuf(original_error_buffer);
  Expect(
      nlohmann::json::parse(nested_internal.body).at("error").at("message") ==
          "Bad Gateway",
      "nested HTTP 502 responses must keep a generic public message");
  Expect(captured_errors.str().find(
             "execute_session: upstream response failed") != std::string::npos,
         "internal logs must retain nested server error details");

  const auto bad_request =
      naim::controller::HttpMessageSupport::BuildJsonResponse(
          400,
          nlohmann::json{{"status", "bad_request"},
                         {"message", "field is required"}},
          {});
  Expect(nlohmann::json::parse(bad_request.body).at("error").at("message") ==
             "field is required",
         "client-correctable 4xx details should remain visible");
  std::cout << "HTTP message support: JSON responses passed\n";
  return 0;
}
