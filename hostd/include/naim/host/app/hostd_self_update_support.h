#pragma once

#include <filesystem>
#include <string>

#include "naim/host/app/hostd_command_support.h"

namespace naim::hostd {

struct HostdSelfUpdateRequest {
  std::string release_tag;
  std::string node_name;
  // naim::NodeProgram
  std::string program;
  // The new image of the program.
  std::string image;
  std::filesystem::path hostd_root;
  std::filesystem::path compose_file;
  std::filesystem::path registry_config_dir;
  std::filesystem::path update_script;
  std::filesystem::path update_log;
  std::string docker_socket_group_id;
  bool registry_config_available = false;
};

struct HostdSelfUpdatePlan {
  std::string script_content;
  std::string launch_command;
  std::string helper_container_name;
};

class HostdSelfUpdateSupport final {
 public:
  // Pull from the installed registry and return the immutable image reference.
  std::string PullUpdateImage(const HostdSelfUpdateRequest& request, const std::string& docker) const;
  HostdSelfUpdatePlan BuildPlan(const HostdSelfUpdateRequest& request) const;

  // The compose file has an image of the program, from any registry, for any
  // GPU backend.
  static bool HasImage(const std::filesystem::path& compose_file, const std::string& program);

 private:
  // Group 1 of the expression is the text before the image.
  static std::string ImageLineExpression(const std::string& program);
  static bool IsPathWithin(
      const std::filesystem::path& child,
      const std::filesystem::path& parent);
  static std::string SanitizeContainerNamePart(const std::string& value);
  static std::string BuildHelperContainerName(
      const std::string& node_name,
      const std::string& release_tag);

  HostdCommandSupport command_support_;
};

}  // namespace naim::hostd
