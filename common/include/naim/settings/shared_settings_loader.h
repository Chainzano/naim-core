#pragma once

#include <string>

#include "naim/settings/compose_settings.h"
#include "naim/settings/environment.h"
#include "naim/settings/hugging_face_settings.h"

namespace naim {

// Reads the settings that the control node and the node agent have in common.
// Only a program calls it.
class SharedSettingsLoader final {
 public:
  explicit SharedSettingsLoader(const Environment& environment);

  HuggingFaceSettings HuggingFace() const;
  ComposeSettings Compose() const;
  // The file with the service token of the Knowledge Vault. It can be empty.
  std::string KnowledgeTokenFile() const;

 private:
  const Environment& environment_;
};

}  // namespace naim
