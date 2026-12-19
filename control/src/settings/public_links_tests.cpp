#include "naim/control/settings/public_links.h"

#include <stdexcept>

int public_links_tests() {
  const auto expect = [](const naim::controller::PublicLinks& links, const std::string& link) {
    if (links.Invite("abc") != link) {
      throw std::runtime_error("expected the link '" + link + "'");
    }
  };
  expect({.invite_path = "/register/{}"}, "");
  expect({.url = "https://example.com/naim/", .invite_path = "/register/{}"},
         "https://example.com/naim/register/abc");
  expect({.url = "https://example.com/naim", .invite_path = "join#{}"},
         "https://example.com/naim/join#abc");
  expect({.url = "https://example.com/naim/", .invite_path = "/register"}, "");
  expect({.url = "https://example.com/naim/"}, "");
  return 0;
}
