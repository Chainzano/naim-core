#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace naim::security {

// Reads operator-controlled credentials. Model input cannot select a plane key path.
class OperatorServiceTokenReader {
 public:
  bool Matches(std::string_view provided, std::string_view expected) const noexcept;
  std::string Read(const std::filesystem::path& path) const;
  // Reads the Knowledge Vault token. An empty path is an error.
  std::string Knowledge(const std::filesystem::path& token_file) const;
  std::string VoiceForPlane(std::string_view plane) const;
};

}  // namespace naim::security
