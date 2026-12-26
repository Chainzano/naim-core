#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace naim {

inline constexpr char kModelBundleManifest[] = ".naim-bundle.json";
inline constexpr char kModelBundleIndex[] = "model.safetensors.index.json";
inline constexpr std::size_t kMaxBundleIndexBytes = 16 * 1024 * 1024;
inline constexpr std::size_t kMaxBundleManifestBytes = 1024 * 1024;
inline constexpr std::size_t kMaxBundleFiles = 1024;
inline constexpr std::size_t kModelBundleChunkBytes = 8 * 1024 * 1024;

struct ModelBundleFile {
  std::string name;
  std::string sha256;
  std::uint64_t size_bytes;
};

struct ModelBundleManifest {
  std::vector<ModelBundleFile> files;
  std::uint64_t size_bytes = 0;
};

// Pin the SHA-256 of these canonical JSON bytes. Files are sorted and flat.
std::optional<ModelBundleManifest> ParseModelBundleManifest(std::string_view bytes);

// Require the weight map to name the manifest shards without paths.
bool IsValidModelBundleIndex(std::string_view bytes, const ModelBundleManifest& manifest);

}  // namespace naim
