#pragma once

#include <cstdlib>
#include <filesystem>

namespace naim::hostd {

// A node must opt in locally. A controller request cannot select a key or image.
inline bool LoraPairEnabled() {
#ifdef __linux__
  const char *profiles = std::getenv("NAIM_LORA_PROFILES");
  const char *image = std::getenv("NAIM_TRAINING_IMAGE");
  std::error_code error;
  return profiles && image && *image && std::filesystem::path(profiles).is_absolute() &&
         std::filesystem::is_directory(profiles, error);
#else
  return false;
#endif
}

} // namespace naim::hostd
