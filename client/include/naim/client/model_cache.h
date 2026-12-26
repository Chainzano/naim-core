#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace naim::client {

class Client;

// Ensure a model exists at directory / (sha256 + ".gguf"). A successful
// download returns true. A verified cache hit returns false. Use the same
// owner-private cache directory for all workers that share a disk quota.
bool EnsureModelCached(const Client &client, const std::string &model_id, const std::string &sha256,
                       std::uint64_t size_bytes, const std::filesystem::path &directory,
                       std::uint64_t max_cache_bytes);

}  // namespace naim::client
