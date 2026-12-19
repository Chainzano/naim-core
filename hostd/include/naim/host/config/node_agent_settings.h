#pragma once

#include <string>

#include "naim/settings/compose_settings.h"
#include "naim/settings/environment.h"
#include "naim/settings/hugging_face_settings.h"

namespace naim::hostd {

// What the services of the node agent get from the program. The control node
// has the same settings for its own services.
struct NodeAgentSettings {
  static NodeAgentSettings Load(const Environment& environment);

  HuggingFaceSettings hugging_face;
  ComposeSettings compose;
  // The file with the service token of the Knowledge Vault.
  std::string knowledge_token_file;
};

}  // namespace naim::hostd
