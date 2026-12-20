#include "naim/settings/shared_settings_loader.h"

#include <utility>

namespace naim {

SharedSettingsLoader::SharedSettingsLoader(Environment environment)
    : environment_(std::move(environment)) {}

HuggingFaceSettings SharedSettingsLoader::HuggingFace() const {
  const HuggingFaceSettings defaults;
  return {.home = environment_.Text("HF_HOME"),
          .cli = environment_.Text("NAIM_HF_CLI_PATH"),
          .python = environment_.Text("NAIM_HF_PYTHON_PATH", defaults.python),
          .auth_script = environment_.Text("NAIM_HF_AUTH_SCRIPT", defaults.auth_script)};
}

ComposeSettings SharedSettingsLoader::Compose() const {
  const ContainerLoggingConfig logging;
  // An empty log variable is a value: it removes the option.
  return {.logging = {.driver = environment_.Find("NAIM_CONTAINER_LOG_DRIVER")
                                    .value_or(logging.driver),
                      .max_size = environment_.Find("NAIM_CONTAINER_LOG_MAX_SIZE")
                                      .value_or(logging.max_size),
                      .max_file = environment_.Find("NAIM_CONTAINER_LOG_MAX_FILE")
                                      .value_or(logging.max_file),
                      .compress = environment_.Find("NAIM_CONTAINER_LOG_COMPRESS")
                                      .value_or(logging.compress)},
          .controller_internal_host = environment_.Text("NAIM_CONTROLLER_INTERNAL_HOST"),
          .controller_url = environment_.Text("NAIM_HOSTD_CONTROLLER_URL")};
}

std::string SharedSettingsLoader::KnowledgeTokenFile() const {
  return environment_.Text("NAIM_KNOWLEDGE_SERVICE_TOKEN_FILE");
}

}  // namespace naim
