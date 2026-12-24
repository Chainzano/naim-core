#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>

#include "naim/state/models.h"

namespace naim::storage {

inline std::string SanitizePathPart(std::string value) {
  for (char& ch : value) {
    const bool ok = std::isalnum(static_cast<unsigned char>(ch)) || ch == '-' || ch == '_' ||
                    ch == '.';
    if (!ok) {
      ch = '-';
    }
  }
  while (value.find("--") != std::string::npos) {
    value.replace(value.find("--"), 2, "-");
  }
  if (value.empty() || value == "." || value == "..") {
    return "model";
  }
  return value;
}

inline std::string ModelFilenameFromUrl(const std::string& url) {
  return std::filesystem::path(url.substr(0, url.find_first_of("?#"))).filename().string();
}

inline std::string ModelTargetFilename(const BootstrapModelSpec& model) {
  if (!model.source_urls.empty()) return ModelFilenameFromUrl(model.source_urls.front());
  if (!model.target_filename.value_or("").empty()) return *model.target_filename;
  if (!model.local_path.value_or("").empty()) {
    const auto filename = std::filesystem::path(*model.local_path).filename().string();
    return filename.empty() ? "model.gguf" : filename;
  }
  if (!model.source_url.value_or("").empty()) return ModelFilenameFromUrl(*model.source_url);
  return "model.gguf";
}

inline std::string PreparedStem(const BootstrapModelSpec& model,
                                const std::filesystem::path& target) {
  const auto stem = target.stem().string();
  return SanitizePathPart(stem.empty() ? model.model_id : stem);
}

inline std::string PreparedFilename(const BootstrapModelSpec& model,
                                    const std::filesystem::path& target) {
  const auto base = PreparedStem(model, target);
  const auto quant = model.quantization.value_or("base");
  return base + (quant.empty() || quant == "base" ? "" : "-" + SanitizePathPart(quant)) +
         ".gguf";
}

inline std::string PreparedUploadPath(const BootstrapModelSpec& model,
                                      const std::string& filename) {
  return "prepared/" + SanitizePathPart(model.model_id) + "/" +
         SanitizePathPart(model.quantization.value_or("base")) + "/" +
         SanitizePathPart(filename);
}

// File and batch publication share the same content-addressed layout.
// The caller checks that the relative path is normal.
inline bool IsArtifactUpload(std::string_view path, const std::string& sha) {
  if (path == "training/artifacts/manifests/" + sha + ".json") return true;
  constexpr std::string_view prefix = "training/artifacts/v2/";
  if (!path.starts_with(prefix)) return false;
  path.remove_prefix(prefix.size());
  return path.size() > 64 + 9 && path.substr(64).starts_with("/payload/") &&
         !path.ends_with('/') &&
         std::all_of(path.begin(), path.begin() + 64,
                     [](unsigned char ch) { return std::isxdigit(ch); });
}

}  // namespace naim::storage
