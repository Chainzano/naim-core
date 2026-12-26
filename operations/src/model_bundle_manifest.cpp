#include "naim/operations/model_bundle_manifest.h"

#include <algorithm>
#include <array>
#include <limits>
#include <nlohmann/json.hpp>
#include <set>

namespace naim {

namespace {

bool IsBundleFileName(std::string_view name) {
  constexpr std::string_view kAlphaNumeric =
      "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
  constexpr std::string_view kCharacters =
      "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_.-";
  constexpr std::array<std::string_view, 9> kExtensions{
      ".json", ".txt", ".model", ".tiktoken", ".vocab", ".bpe", ".jinja", ".safetensors", ".spm"};
  if (name.empty() || name.size() > 255 || kAlphaNumeric.find(name.front()) == name.npos ||
      name.find_first_not_of(kCharacters) != name.npos) {
    return false;
  }
  const auto dot = name.rfind('.');
  return dot != name.npos && std::ranges::find(kExtensions, name.substr(dot)) != kExtensions.end();
}

}  // namespace

std::optional<ModelBundleManifest> ParseModelBundleManifest(std::string_view bytes) {
  if (bytes.empty() || bytes.size() > kMaxBundleManifestBytes) {
    return std::nullopt;
  }
  try {
    const auto value = nlohmann::json::parse(bytes);
    if (!value.is_object() || value.size() != 2 || value.at("version") != 1 ||
        !value.at("version").is_number_unsigned() || value.dump() != bytes) {
      return std::nullopt;
    }
    const auto& files = value.at("files");
    if (!files.is_array() || files.empty() || files.size() > kMaxBundleFiles) {
      return std::nullopt;
    }
    ModelBundleManifest manifest;
    bool config = false;
    std::size_t weight_count = 0;
    bool has_index = false;
    for (const auto& file : files) {
      if (!file.is_object() || file.size() != 3 || !file.at("size_bytes").is_number_unsigned()) {
        return std::nullopt;
      }
      ModelBundleFile item{file.at("name").get<std::string>(), file.at("sha256").get<std::string>(),
                           file.at("size_bytes").get<std::uint64_t>()};
      if (!IsBundleFileName(item.name) ||
          (!manifest.files.empty() && manifest.files.back().name >= item.name) ||
          item.sha256.size() != 64 ||
          item.sha256.find_first_not_of("0123456789abcdef") != item.sha256.npos ||
          item.size_bytes > std::numeric_limits<std::int64_t>::max() - manifest.size_bytes) {
        return std::nullopt;
      }
      config |= item.name == "config.json" && item.size_bytes != 0;
      if (item.name.ends_with(".safetensors")) {
        if (!item.size_bytes) {
          return std::nullopt;
        }
        ++weight_count;
      }
      if (item.name == kModelBundleIndex) {
        if (!item.size_bytes || item.size_bytes > kMaxBundleIndexBytes) {
          return std::nullopt;
        }
        has_index = true;
      }
      manifest.size_bytes += item.size_bytes;
      manifest.files.push_back(std::move(item));
    }
    if (!config || weight_count == 0 || (weight_count > 1 && !has_index)) {
      return std::nullopt;
    }
    return manifest;
  } catch (const nlohmann::json::exception&) {
    return std::nullopt;
  }
}

bool IsValidModelBundleIndex(std::string_view bytes, const ModelBundleManifest& manifest) {
  if (bytes.empty() || bytes.size() > kMaxBundleIndexBytes) {
    return false;
  }
  std::set<std::string> shards;
  for (const auto& file : manifest.files) {
    if (file.name.ends_with(".safetensors")) {
      shards.insert(file.name);
    }
  }
  try {
    const auto value = nlohmann::json::parse(bytes);
    const auto& weights = value.at("weight_map");
    if (!weights.is_object() || weights.empty()) {
      return false;
    }
    std::set<std::string> referenced;
    for (const auto& [weight, file] : weights.items()) {
      if (weight.empty() || !file.is_string() ||
          !shards.contains(file.get_ref<const std::string&>())) {
        return false;
      }
      referenced.insert(file.get_ref<const std::string&>());
    }
    return referenced == shards;
  } catch (const nlohmann::json::exception&) {
    return false;
  }
}

}  // namespace naim
