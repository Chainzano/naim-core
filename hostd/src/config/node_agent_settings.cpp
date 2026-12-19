#include "naim/host/config/node_agent_settings.h"

#include "naim/settings/shared_settings_loader.h"

namespace naim::hostd {

NodeAgentSettings NodeAgentSettings::Load(const Environment& environment) {
  const SharedSettingsLoader loader(environment);
  return {.hugging_face = loader.HuggingFace(),
          .compose = loader.Compose(),
          .knowledge_token_file = loader.KnowledgeTokenFile()};
}

}  // namespace naim::hostd
