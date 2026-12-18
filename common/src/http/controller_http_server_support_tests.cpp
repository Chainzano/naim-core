#include "naim/http/controller_http_server_support.h"

#include <stdexcept>
#include <string>

namespace {

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void ExpectInvalidFraming(const std::string& request, const std::string& message) {
  try {
    (void)naim::controller::ControllerHttpServerSupport::ExpectedRequestBytes(request);
  } catch (const std::invalid_argument&) {
    return;
  }
  throw std::runtime_error(message);
}

}  // namespace

int controller_http_server_support_tests() {
  using naim::controller::ControllerHttpServerSupport;
  Expect(
      ControllerHttpServerSupport::ExpectedRequestBytes(
          "POST / HTTP/1.1\r\nContent-Length: 4\r\n\r\ntest") == 42,
      "valid Content-Length should produce the complete request size");
  Expect(
      ControllerHttpServerSupport::ExpectedRequestBytes("GET / HTTP/1.1\r\n\r\n") == 18,
      "request without a body should end after headers");
  Expect(
      ControllerHttpServerSupport::Expects100Continue(
          "POST / HTTP/1.1\r\nContent-Length: 4\r\nExpect: 100-Continue\r\n\r\n"),
      "Expect 100-continue should be recognized case-insensitively after complete headers");
  Expect(
      !ControllerHttpServerSupport::Expects100Continue(
          "POST / HTTP/1.1\r\nContent-Length: 4\r\nExpect: 100-continue\r\n"),
      "an incomplete header section should not trigger an interim response");
  Expect(
      !ControllerHttpServerSupport::Expects100Continue(
          "POST / HTTP/1.1\r\nContent-Length: 4\r\n\r\n"),
      "a normal request should not trigger an interim response");
  ExpectInvalidFraming(
      "POST / HTTP/1.1\r\nContent-Length: nope\r\n\r\n",
      "non-numeric Content-Length must be rejected");
  ExpectInvalidFraming(
      "POST / HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\n",
      "duplicate Content-Length must be rejected");
  ExpectInvalidFraming(
      "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n",
      "unsupported Transfer-Encoding must be rejected");
  ExpectInvalidFraming(
      "POST / HTTP/1.1\r\nContent-Length: 184467440737095516160\r\n\r\n",
      "overflowing Content-Length must be rejected");
  return 0;
}
