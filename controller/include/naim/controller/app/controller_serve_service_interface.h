#pragma once

#include <optional>
#include <string>

namespace naim::controller {

class IControllerServeService {
 public:
  virtual ~IControllerServeService() = default;

  virtual int Serve(const std::string &listen_host, int listen_port,
                    const std::optional<std::string> &requested_ui_root,
                    const std::optional<std::string> &skills_factory_upstream,
                    const std::optional<std::string> &internal_listen_host) = 0;
  virtual int ServeSkillsFactory(
      const std::string &listen_host,
      int listen_port) = 0;
};

}  // namespace naim::controller
