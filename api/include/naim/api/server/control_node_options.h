#pragma once

#include <optional>
#include <string>

#include "naim/control/model/llama_cpp_tool_paths.h"

namespace naim::controller {

struct ControlNodeOptions {
  std::string db_path;
  std::string artifacts_root;
  std::string listen_host = "127.0.0.1";
  int listen_port = 18080;
  // A second listener for the containers of this node.
  std::optional<std::string> internal_listen_host;
  // A Skills Factory in another process. Without it this process has it.
  std::optional<std::string> skills_factory_upstream;
  // An installed program gives the tools with NAIM_MODEL_LIBRARY_CONVERT_SCRIPT
  // and NAIM_MODEL_LIBRARY_QUANTIZE_BIN.
  LlamaCppToolPaths conversion_tools;
};

}  // namespace naim::controller
