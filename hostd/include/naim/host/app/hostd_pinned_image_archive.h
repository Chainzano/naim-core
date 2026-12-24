#pragma once

#include <filesystem>
#include <functional>
#include <set>
#include <string>
#include <string_view>

namespace naim::hostd {

struct PinnedImageArchive {
  std::set<std::string> files;
  std::string manifest;
};

// Checks the Docker manifest, configuration, and uncompressed layer bytes.
// Returns the entries that form the single approved Docker image.
PinnedImageArchive VerifyPinnedImageArchive(
    const std::filesystem::path& archive, const std::string& image,
    const std::string& content_id, const std::string& runtime_pin);

// Writes only the approved Docker entries. This excludes OCI indexes and other
// metadata that a different Docker image store could use to select an image.
void WritePinnedImageArchive(const std::filesystem::path& archive,
                             const PinnedImageArchive& approved,
                             const std::function<bool(std::string_view)>& write);

}  // namespace naim::hostd
