#pragma once

#if defined(_WIN32)
#include <filesystem>

namespace naim {

// Creates a new directory with access for this user and the system only.
// Throws std::system_error if the directory already exists or creation fails.
void CreateWindowsPrivateDirectory(const std::filesystem::path& path);

}  // namespace naim
#endif
