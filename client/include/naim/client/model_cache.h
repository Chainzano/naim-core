#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace naim::client {

class Client;

struct ModelCacheLease {
  std::shared_ptr<void> pin;
  bool downloaded = false;
  std::size_t evicted = 0;
  explicit operator bool() const { return bool(pin); }
};

// Check the presence, type, owner and size of a file without reading its contents.
bool HasCachedModel(const std::string &sha256, std::uint64_t size_bytes,
                    const std::filesystem::path &directory);

// Verify a file and hold a shared lock until the lease is released. If client
// is null, return an empty lease when there is no verified file. Otherwise
// download the file and evict unprotected entries to meet the quota.
// The optional callback runs under the cache lock when cleanup is needed.
// Return the digests still in use by consumers that outlive their leases.
ModelCacheLease AcquireCachedModel(
    const Client *client, const std::string &model_id, const std::string &sha256,
    std::uint64_t size_bytes, const std::filesystem::path &directory, std::uint64_t max_cache_bytes,
    const std::function<std::vector<std::string>()> &protected_digests = {});

// Bundles use the same quota and protection callback as single files.
// The mounted directory is bundle-<sha256> under the cache directory.
bool HasCachedModelBundle(const std::string &sha256, std::uint64_t size_bytes,
                          const std::filesystem::path &directory);
ModelCacheLease AcquireCachedModelBundle(
    const Client *client, const std::string &model_id, const std::string &sha256,
    std::uint64_t size_bytes, const std::filesystem::path &directory, std::uint64_t max_cache_bytes,
    const std::function<std::vector<std::string>()> &protected_digests = {});

}  // namespace naim::client
