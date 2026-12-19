#include "naim/control/infra/public_link.h"

#include <cstdlib>
#include <stdexcept>

int public_link_tests() {
  const auto expect = [](const std::string& link) {
    if (naim::controller::PublicLink("NAIM_INVITE_PATH", "abc") != link) {
      throw std::runtime_error("expected the link '" + link + "'");
    }
  };
  unsetenv("NAIM_PUBLIC_URL");
  setenv("NAIM_INVITE_PATH", "/register/{}", 1);
  expect("");
  setenv("NAIM_PUBLIC_URL", "https://example.com/naim/", 1);
  expect("https://example.com/naim/register/abc");
  setenv("NAIM_INVITE_PATH", "join#{}", 1);
  expect("https://example.com/naim/join#abc");
  setenv("NAIM_INVITE_PATH", "/register", 1);
  expect("");
  unsetenv("NAIM_INVITE_PATH");
  expect("");
  unsetenv("NAIM_PUBLIC_URL");
  return 0;
}
