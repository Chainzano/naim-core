#include "naim/control/settings/public_links.h"

#include <utility>

namespace naim::controller {

std::string PublicLinks::Invite(const std::string& token) const {
  return Link(invite_path, token);
}

std::string PublicLinks::Login(const std::string& token) const { return Link(login_path, token); }

std::string PublicLinks::TrainingRun(const std::string& run_id) const {
  return Link(training_run_path, run_id);
}

std::string PublicLinks::Link(std::string path, const std::string& value) const {
  const auto place = path.find("{}");
  if (url.empty() || place == std::string::npos) {
    return {};
  }
  path.replace(place, 2, value);
  std::string root = url;
  while (root.ends_with('/')) {
    root.pop_back();
  }
  return root + (path.starts_with('/') ? "" : "/") + path;
}

}  // namespace naim::controller
