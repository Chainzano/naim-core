#pragma once

#include <filesystem>
#include <string>

namespace naim {

// Write and flush a temporary file before replacing the destination.
void WriteLocalFileAtomically(const std::filesystem::path& path, const std::string& contents);

}  // namespace naim
