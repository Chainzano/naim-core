#pragma once

#include <string>

namespace naim::controller {

// The addresses of the Web UI pages. A path has "{}" in place of the value,
// for example "/register/{}". Without its address or its path a link is empty:
// the control node knows no pages of the Web UI.
struct PublicLinks {
  std::string url;
  std::string invite_path;
  std::string login_path;
  std::string training_run_path;

  std::string Invite(const std::string& token) const;
  std::string Login(const std::string& token) const;
  std::string TrainingRun(const std::string& run_id) const;

 private:
  std::string Link(std::string path, const std::string& value) const;
};

}  // namespace naim::controller
