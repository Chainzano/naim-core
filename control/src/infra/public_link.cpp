#include "naim/control/infra/public_link.h"

#include <cstdlib>

namespace naim::controller {

std::string PublicLink(const char* path_variable, const std::string& value) {
  const char* base = std::getenv("NAIM_PUBLIC_URL");
  const char* path = std::getenv(path_variable);
  if (base == nullptr || *base == '\0' || path == nullptr) return {};
  std::string link = path;
  const auto place = link.find("{}");
  if (place == std::string::npos) return {};
  link.replace(place, 2, value);
  std::string root = base;
  while (root.ends_with('/')) root.pop_back();
  return root + (link.starts_with('/') ? "" : "/") + link;
}

}  // namespace naim::controller
