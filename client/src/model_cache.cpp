#include "naim/client/model_cache.h"

#include "naim/client/client.h"
#include "naim/client/client_request_error.h"
#include "naim/client/client_transport_error.h"
#include "naim/client/sha256.h"

#if defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string_view>
#include <system_error>
#include <thread>
#endif

namespace naim::client {

#if defined(__linux__)
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr std::size_t kChunkBytes = 1024 * 1024;
constexpr std::size_t kEncodedChunkBytes = 4 * ((kChunkBytes + 2) / 3);
constexpr auto kCacheTimeout = 30min;
constexpr auto kRequestTimeout = 30s;
constexpr char kStaging[] = ".naim-model.part";

class File final {
 public:
  explicit File(int fd) : fd_(fd) {}
  ~File() {
    if (fd_ >= 0) {
      close(fd_);
    }
  }
  File(const File &) = delete;
  File &operator=(const File &) = delete;
  int Get() const { return fd_; }

 private:
  int fd_;
};

void RequireIo(bool ok, const char *message) {
  if (!ok) {
    throw std::system_error(errno, std::generic_category(), message);
  }
}

struct stat Status(int fd) {
  struct stat result{};
  RequireIo(fstat(fd, &result) == 0, "Cannot inspect the model cache file.");
  return result;
}

void RequirePrivateFile(const struct stat &status) {
  if (!S_ISREG(status.st_mode) || status.st_uid != geteuid() || status.st_nlink != 1 ||
      (status.st_mode & 0022) != 0 || status.st_size < 0) {
    throw ClientRequestError("The model cache contains a file with unsafe type or ownership.");
  }
}

void RequireTime(Clock::time_point deadline) {
  if (Clock::now() >= deadline) {
    throw ClientTransportError("The model cache operation timed out.");
  }
}

void LockCache(int fd, Clock::time_point deadline) {
  while (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    RequireIo(errno == EWOULDBLOCK || errno == EINTR, "Cannot lock the model cache.");
    RequireTime(deadline);
    std::this_thread::sleep_for(100ms);
  }
}

bool IsVerified(int fd, const std::string &sha256, std::uint64_t size, Clock::time_point deadline) {
  const auto status = Status(fd);
  RequirePrivateFile(status);
  if (static_cast<std::uint64_t>(status.st_size) != size) {
    return false;
  }
  Sha256 digest;
  std::array<char, 64 * 1024> buffer{};
  std::uint64_t checked = 0;
  while (checked < size) {
    RequireTime(deadline);
    const auto count =
        read(fd, buffer.data(), std::min<std::uint64_t>(buffer.size(), size - checked));
    if (count < 0 && errno == EINTR) {
      continue;
    }
    RequireIo(count >= 0, "Cannot read the cached model.");
    if (!count) {
      return false;
    }
    const auto bytes = static_cast<std::size_t>(count);
    digest.Update({buffer.data(), bytes});
    checked += bytes;
  }
  return digest.Hex() == sha256 && Status(fd).st_size == status.st_size;
}

void RemoveInterruptedDownload(int directory) {
  struct stat status{};
  if (fstatat(directory, kStaging, &status, AT_SYMLINK_NOFOLLOW) != 0) {
    RequireIo(errno == ENOENT, "Cannot inspect the incomplete model download.");
    return;
  }
  RequirePrivateFile(status);
  RequireIo(unlinkat(directory, kStaging, 0) == 0, "Cannot remove the incomplete model download.");
}

struct DirectoryCloser {
  void operator()(DIR *value) const { closedir(value); }
};

void CheckQuota(int directory, std::uint64_t max_bytes, std::uint64_t size) {
  const int reader = openat(directory, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  RequireIo(reader >= 0, "Cannot open the model cache for listing.");
  const std::unique_ptr<DIR, DirectoryCloser> listing(fdopendir(reader));
  if (!listing) {
    const auto error = errno;
    close(reader);
    throw std::system_error(error, std::generic_category(), "Cannot list the model cache.");
  }

  std::uint64_t remaining = max_bytes - size;
  while (true) {
    errno = 0;
    const auto *entry = readdir(listing.get());
    if (!entry) {
      RequireIo(errno == 0, "Cannot list the model cache.");
      return;
    }
    if (!std::string_view(entry->d_name).ends_with(".gguf")) {
      continue;
    }
    struct stat status{};
    RequireIo(fstatat(directory, entry->d_name, &status, AT_SYMLINK_NOFOLLOW) == 0,
              "Cannot inspect the model cache entry.");
    RequirePrivateFile(status);
    const auto bytes = static_cast<std::uint64_t>(status.st_size);
    if (bytes > remaining) {
      throw ClientRequestError("The model download would exceed the cache quota.");
    }
    remaining -= bytes;
  }
}

std::string Decode(std::string_view encoded, std::uint64_t remaining) {
  if (encoded.empty() || encoded.size() > kEncodedChunkBytes || encoded.size() % 4 != 0) {
    throw ClientTransportError("The controller returned an invalid model chunk.");
  }
  const std::size_t padding = encoded.ends_with("==") ? 2 : encoded.ends_with('=') ? 1 : 0;
  if (encoded.substr(0, encoded.size() - padding).find('=') != encoded.npos) {
    throw ClientTransportError("The controller returned invalid model chunk padding.");
  }
  std::string decoded(encoded.size() / 4 * 3, '\0');
  const int bytes = EVP_DecodeBlock(reinterpret_cast<unsigned char *>(decoded.data()),
                                    reinterpret_cast<const unsigned char *>(encoded.data()),
                                    static_cast<int>(encoded.size()));
  if (bytes < 0 || static_cast<std::size_t>(bytes) <= padding) {
    throw ClientTransportError("The controller returned invalid model chunk encoding.");
  }
  decoded.resize(static_cast<std::size_t>(bytes) - padding);
  if (decoded.size() > kChunkBytes || decoded.size() > remaining) {
    throw ClientTransportError("The controller returned an oversized model chunk.");
  }
  return decoded;
}

void Write(int fd, std::string_view data) {
  while (!data.empty()) {
    const auto count = write(fd, data.data(), data.size());
    if (count < 0 && errno == EINTR) {
      continue;
    }
    RequireIo(count >= 0, "Cannot write the model cache file.");
    if (!count) {
      throw ClientTransportError("The model cache write made no progress.");
    }
    data.remove_prefix(static_cast<std::size_t>(count));
  }
}

void Download(const Client &client, int fd, const std::string &model_id, const std::string &sha256,
              std::uint64_t size, Clock::time_point deadline) {
  Sha256 digest;
  std::uint64_t offset = 0;
  while (offset < size) {
    const auto response = [&] {
      for (int attempt = 0;; ++attempt) {
        RequireTime(deadline);
        const auto timeout = std::min<std::chrono::milliseconds>(
            kRequestTimeout, std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()));
        auto result = client.Call(
            {.operation = "models.export",
             .query = {{"model_id", model_id}, {"offset", std::to_string(offset)}},
             .timeout = std::max(1ms, timeout)});
        if (result.status < 500 || result.status > 504 || result.status == 501 || attempt >= 3) {
          return result;
        }
        std::this_thread::sleep_for(200ms * (1 << attempt));
      }
    }();
    if (!response.Succeeded() || response.body.size() > kEncodedChunkBytes + 1024) {
      throw ClientTransportError("Cannot download a model chunk from the controller.");
    }
    const auto chunk = response.Json();
    if (!chunk.is_object() || !chunk.contains("model_id") || chunk["model_id"] != model_id ||
        !chunk.contains("offset") || !chunk["offset"].is_number_unsigned() ||
        chunk["offset"].get<std::uint64_t>() != offset || !chunk.contains("size_bytes") ||
        !chunk["size_bytes"].is_number_unsigned() ||
        chunk["size_bytes"].get<std::uint64_t>() != size || !chunk.contains("data_base64") ||
        !chunk["data_base64"].is_string()) {
      throw ClientTransportError("The controller model export does not match the catalog.");
    }
    const auto decoded = Decode(chunk["data_base64"].get_ref<const std::string &>(), size - offset);
    digest.Update(decoded);
    Write(fd, decoded);
    offset += decoded.size();
  }
  if (digest.Hex() != sha256) {
    throw ClientTransportError("The downloaded model does not match the expected SHA-256.");
  }
}

}  // namespace

bool EnsureModelCached(const Client &client, const std::string &model_id, const std::string &sha256,
                       std::uint64_t size_bytes, const std::filesystem::path &directory,
                       std::uint64_t max_cache_bytes) {
  if (sha256.size() != 64 || sha256.find_first_not_of("0123456789abcdef") != sha256.npos) {
    throw ClientRequestError("Use a lowercase SHA-256 for the model file.");
  }
  if (!directory.is_absolute() || model_id.empty() || model_id.size() > 128 || !size_bytes ||
      size_bytes > max_cache_bytes) {
    throw ClientRequestError("The model cache parameters are invalid or exceed the cache quota.");
  }

  const auto deadline = Clock::now() + kCacheTimeout;
  auto path = directory.lexically_normal();
  if (!path.has_filename() && path.has_relative_path()) {
    path = path.parent_path();
  }
  const File root(open(path.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  RequireIo(root.Get() >= 0, "Cannot open the model cache directory.");
  const auto status = Status(root.Get());
  if (status.st_uid != geteuid() || (status.st_mode & 0077) != 0) {
    throw ClientRequestError(
        "The model cache directory must be private and "
        "owned by the current user.");
  }

  const File lock(openat(root.Get(), ".naim-model.lock",
                         O_RDWR | O_CREAT | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW, 0600));
  RequireIo(lock.Get() >= 0, "Cannot open the model cache lock.");
  RequirePrivateFile(Status(lock.Get()));
  LockCache(lock.Get(), deadline);
  RemoveInterruptedDownload(root.Get());

  const auto name = sha256 + ".gguf";
  {
    const File cached(
        openat(root.Get(), name.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
    if (cached.Get() < 0) {
      RequireIo(errno == ENOENT, "Cannot open the cached model.");
    } else {
      if (IsVerified(cached.Get(), sha256, size_bytes, deadline)) {
        return false;
      }
      RequireIo(unlinkat(root.Get(), name.c_str(), 0) == 0,
                "Cannot remove the invalid cached model.");
    }
  }

  CheckQuota(root.Get(), max_cache_bytes, size_bytes);
  const File output(
      openat(root.Get(), kStaging, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
  RequireIo(output.Get() >= 0, "Cannot create a file for the model download.");
  try {
    Download(client, output.Get(), model_id, sha256, size_bytes, deadline);
    // The inference container can use a different UID. The private directory
    // controls access on the host. Docker mounts the final file read-only.
    RequireIo(fchmod(output.Get(), 0444) == 0, "Cannot set permissions on the cached model.");
    RequireIo(fsync(output.Get()) == 0, "Cannot flush the cached model.");
    RequireIo(renameat(root.Get(), kStaging, root.Get(), name.c_str()) == 0,
              "Cannot publish the cached model.");
    RequireIo(fsync(root.Get()) == 0, "Cannot flush the model cache directory.");
  } catch (...) {
    unlinkat(root.Get(), kStaging, 0);
    throw;
  }
  return true;
}

#else

bool EnsureModelCached(const Client &, const std::string &, const std::string &, std::uint64_t,
                       const std::filesystem::path &, std::uint64_t) {
  throw ClientRequestError("The local model cache requires Linux.");
}

#endif

}  // namespace naim::client
