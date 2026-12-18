#pragma once

#include <string>

namespace naim::controller {

enum class WebUiComposeMode;

class IWebUiService {
 public:
  virtual ~IWebUiService() = default;

  virtual int Ensure(
      const std::string& web_ui_root,
      int listen_port,
      const std::string& controller_upstream,
      WebUiComposeMode compose_mode) const = 0;
  virtual int ShowStatus(const std::string& web_ui_root) const = 0;
  virtual int Stop(
      const std::string& web_ui_root,
      WebUiComposeMode compose_mode) const = 0;
};

}  // namespace naim::controller
