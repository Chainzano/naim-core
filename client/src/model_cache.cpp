#include "naim/client/model_cache.h"

#include "naim/client/client.h"
#include "naim/client/client_request_error.h"
#include "naim/client/client_transport_error.h"
#include "naim/client/sha256.h"
#include "naim/operations/model_bundle_manifest.h"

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
#include <limits>
#include <memory>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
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
  File(File &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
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

bool IsDigest(std::string_view value) {
  return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == value.npos;
}

int OpenCacheDirectory(const std::filesystem::path &directory) {
  if (!directory.is_absolute()) {
    throw ClientRequestError("Use an absolute path for the model cache directory.");
  }
  auto path = directory.lexically_normal();
  if (!path.has_filename() && path.has_relative_path()) {
    path = path.parent_path();
  }
  const int fd = open(path.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  RequireIo(fd >= 0, "Cannot open the model cache directory.");
  try {
    const auto status = Status(fd);
    if (status.st_uid != geteuid() || (status.st_mode & 0077) != 0) {
      throw ClientRequestError(
          "The model cache directory must be private and owned by the current user.");
    }
  } catch (...) {
    close(fd);
    throw;
  }
  return fd;
}

std::shared_ptr<File> OpenModel(int directory, const std::string &name) {
  File file(openat(directory, name.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
  if (file.Get() < 0) {
    RequireIo(errno == ENOENT, "Cannot open the cached model.");
    return {};
  }
  RequirePrivateFile(Status(file.Get()));
  return std::make_shared<File>(std::move(file));
}

bool TryExclusiveLock(int fd) {
  while (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    if (errno == EWOULDBLOCK) {
      return false;
    }
    RequireIo(errno == EINTR, "Cannot lock a cached model.");
  }
  return true;
}

ModelCacheLease Lease(const std::shared_ptr<File> &file, bool downloaded, std::size_t evicted) {
  RequireIo(flock(file->Get(), LOCK_SH | LOCK_NB) == 0, "Cannot pin the cached model.");
  const timespec touch[] = {{.tv_sec = 0, .tv_nsec = UTIME_OMIT},
                            {.tv_sec = 0, .tv_nsec = UTIME_NOW}};
  RequireIo(futimens(file->Get(), touch) == 0, "Cannot update the last use of the cached model.");
  return {.pin = file, .downloaded = downloaded, .evicted = evicted};
}

bool IsBundleName(std::string_view name) {
  return name.starts_with("bundle-") && IsDigest(name.substr(7));
}

std::shared_ptr<File> OpenCacheBundle(int directory, const std::string &name) {
  File result(openat(directory, name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (result.Get() < 0) {
    RequireIo(errno == ENOENT, "Cannot open the cached model directory.");
    return {};
  }
  const auto status = Status(result.Get());
  if (!S_ISDIR(status.st_mode) || status.st_uid != geteuid() || (status.st_mode & 0022) != 0) {
    throw ClientRequestError("The model cache contains a directory with unsafe type or ownership.");
  }
  return std::make_shared<File>(std::move(result));
}

template <class Visit>
void VisitCacheBundle(int fd, Visit visit) {
  const int descriptor = openat(fd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  RequireIo(descriptor >= 0, "Cannot open the cached model directory for listing.");
  const std::unique_ptr<DIR, DirectoryCloser> listing(fdopendir(descriptor));
  if (!listing) {
    close(descriptor);
    throw ClientRequestError("Cannot list the cached model directory.");
  }
  std::size_t count = 0;
  while (true) {
    errno = 0;
    const auto *entry = readdir(listing.get());
    if (!entry) {
      RequireIo(errno == 0, "Cannot list the cached model directory.");
      return;
    }
    const std::string_view name(entry->d_name);
    if (name == "." || name == "..") {
      continue;
    }
    if (++count > kMaxBundleFiles + 1) {
      throw ClientRequestError("The cached model directory has too many files.");
    }
    struct stat status {};
    RequireIo(fstatat(fd, entry->d_name, &status, AT_SYMLINK_NOFOLLOW) == 0,
              "Cannot inspect a cached bundle file.");
    RequirePrivateFile(status);
    visit(entry->d_name, status);
  }
}

std::uint64_t BundleDiskBytes(int fd) {
  std::uint64_t bytes = 0;
  VisitCacheBundle(fd, [&](const char *name, const struct stat &status) {
    if (std::string_view(name) == kModelBundleManifest) {
      return;
    }
    const auto size = static_cast<std::uint64_t>(status.st_size);
    if (size > std::numeric_limits<std::uint64_t>::max() - bytes) {
      throw ClientRequestError("The cached model directory is too large.");
    }
    bytes += size;
  });
  return bytes;
}

void RemoveCacheBundle(int parent, int fd, const std::string &name) {
  std::vector<std::string> files;
  VisitCacheBundle(fd, [&](const char *file, const struct stat &) { files.emplace_back(file); });
  for (const auto &file : files) {
    RequireIo(unlinkat(fd, file.c_str(), 0) == 0, "Cannot remove a cached bundle file.");
  }
  RequireIo(unlinkat(parent, name.c_str(), AT_REMOVEDIR) == 0,
            "Cannot remove the cached directory.");
}

constexpr char kStagingBundle[] = ".naim-bundle.part";

void RemoveInterruptedBundle(int fd) {
  if (const auto previous = OpenCacheBundle(fd, kStagingBundle)) {
    RemoveCacheBundle(fd, previous->Get(), kStagingBundle);
  }
}

std::optional<std::string> ReadSmallFile(int fd, std::size_t max_bytes) {
  const auto status = Status(fd);
  if (status.st_size < 0 || static_cast<std::uint64_t>(status.st_size) > max_bytes) {
    return std::nullopt;
  }
  std::string bytes(static_cast<std::size_t>(status.st_size), '\0');
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const auto count =
        pread(fd, bytes.data() + offset, bytes.size() - offset, static_cast<off_t>(offset));
    if (count < 0 && errno == EINTR) {
      continue;
    }
    RequireIo(count >= 0, "Cannot read the cached bundle manifest.");
    if (!count) {
      return std::nullopt;
    }
    offset += static_cast<std::size_t>(count);
  }
  return bytes;
}

std::optional<ModelBundleManifest> PinnedManifest(std::string_view bytes, const std::string &sha256,
                                                  std::uint64_t size) {
  if (bytes.size() > kMaxBundleManifestBytes) {
    return std::nullopt;
  }
  Sha256 digest;
  digest.Update(bytes);
  if (digest.Hex() != sha256) {
    return std::nullopt;
  }
  auto manifest = ParseModelBundleManifest(bytes);
  if (!manifest || manifest->size_bytes != size) {
    return std::nullopt;
  }
  return manifest;
}

bool IsCompleteBundle(int fd, const std::string &sha256, std::uint64_t size, bool verify,
                      Clock::time_point deadline) {
  const auto file = OpenModel(fd, kModelBundleManifest);
  if (!file) {
    return false;
  }
  const auto bytes = ReadSmallFile(file->Get(), kMaxBundleManifestBytes);
  if (!bytes) {
    return false;
  }
  const auto manifest = PinnedManifest(*bytes, sha256, size);
  if (!manifest) {
    return false;
  }
  std::size_t count = 0;
  VisitCacheBundle(fd, [&](const char *, const struct stat &) { ++count; });
  if (count != manifest->files.size() + 1) {
    return false;
  }
  for (const auto &entry : manifest->files) {
    const auto contained = OpenModel(fd, entry.name);
    if (!contained ||
        static_cast<std::uint64_t>(Status(contained->Get()).st_size) != entry.size_bytes ||
        (verify && !IsVerified(contained->Get(), entry.sha256, entry.size_bytes, deadline))) {
      return false;
    }
    if (verify && entry.name == kModelBundleIndex) {
      const auto index = ReadSmallFile(contained->Get(), kMaxBundleIndexBytes);
      if (!index || !IsValidModelBundleIndex(*index, *manifest)) {
        return false;
      }
    }
  }
  return true;
}

using DigestProvider = std::function<std::vector<std::string>()>;

bool IsProtected(const std::vector<std::string> &digests, std::string_view filename) {
  const auto hash = IsBundleName(filename) ? filename.substr(7) : filename.substr(0, 64);
  return std::ranges::find(digests, hash) != digests.end() ||
         std::ranges::find(digests, filename) != digests.end();
}

std::size_t MakeSpace(int directory, std::uint64_t max_bytes, std::uint64_t size,
                      const DigestProvider &protected_digests) {
  const int reader = openat(directory, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  RequireIo(reader >= 0, "Cannot open the model cache for listing.");
  const std::unique_ptr<DIR, DirectoryCloser> listing(fdopendir(reader));
  if (!listing) {
    const auto error = errno;
    close(reader);
    throw std::system_error(error, std::generic_category(), "Cannot list the model cache.");
  }

  struct Entry {
    std::string name;
    std::uint64_t bytes;
    timespec last_used;
  };
  std::vector<Entry> entries;
  std::uint64_t used = 0;
  while (true) {
    errno = 0;
    const auto *entry = readdir(listing.get());
    if (!entry) {
      RequireIo(errno == 0, "Cannot list the model cache.");
      break;
    }
    const std::string_view name(entry->d_name);
    const bool is_bundle = IsBundleName(name);
    if (!is_bundle &&
        (name.size() != 69 || !name.ends_with(".gguf") || !IsDigest(name.substr(0, 64)))) {
      continue;
    }
    struct stat status{};
    RequireIo(fstatat(directory, entry->d_name, &status, AT_SYMLINK_NOFOLLOW) == 0,
              "Cannot inspect the model cache entry.");
    std::uint64_t bytes{};
    if (is_bundle) {
      const auto bundle = OpenCacheBundle(directory, std::string(name));
      if (!bundle) {
        continue;
      }
      bytes = BundleDiskBytes(bundle->Get());
    } else {
      RequirePrivateFile(status);
      bytes = static_cast<std::uint64_t>(status.st_size);
    }
    if (bytes > std::numeric_limits<std::uint64_t>::max() - used) {
      throw ClientRequestError("The total size of the model cache is too large.");
    }
    used += bytes;
    entries.push_back({std::string(name), bytes, status.st_mtim});
  }

  const auto available_for_entries = max_bytes - size;
  if (used <= available_for_entries) {
    return 0;
  }

  const auto protected_files = protected_digests ? protected_digests() : std::vector<std::string>{};
  std::ranges::sort(entries, [](const auto &left, const auto &right) {
    return std::tie(left.last_used.tv_sec, left.last_used.tv_nsec, left.name) <
           std::tie(right.last_used.tv_sec, right.last_used.tv_nsec, right.name);
  });
  std::vector<std::pair<std::string, std::shared_ptr<File>>> eviction;
  for (const auto &entry : entries) {
    if (IsProtected(protected_files, entry.name)) {
      continue;
    }
    auto file = IsBundleName(entry.name) ? OpenCacheBundle(directory, entry.name)
                                         : OpenModel(directory, entry.name);
    if (!file || !TryExclusiveLock(file->Get())) {
      continue;
    }
    eviction.emplace_back(entry.name, std::move(file));
    used -= entry.bytes;
    if (used <= available_for_entries) {
      break;
    }
  }
  if (used > available_for_entries) {
    throw ClientRequestError("The model download would exceed the cache quota with active models.");
  }
  for (const auto &[name, file] : eviction) {
    if (IsBundleName(name)) {
      RemoveCacheBundle(directory, file->Get(), name);
    } else {
      RequireIo(unlinkat(directory, name.c_str(), 0) == 0, "Cannot evict the cached model.");
    }
  }
  return eviction.size();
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

ClientResponse RetryTransfer(const Client &client, const std::string &operation,
                             const std::vector<std::pair<std::string, std::string>> &query,
                             Clock::time_point deadline) {
  for (int attempt = 0;; ++attempt) {
    RequireTime(deadline);
    const auto timeout = std::min<std::chrono::milliseconds>(
        kRequestTimeout, std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()));
    auto result =
        client.Call({.operation = operation, .query = query, .timeout = std::max(1ms, timeout)});
    if (result.status < 500 || result.status > 504 || result.status == 501 || attempt >= 3) {
      return result;
    }
    std::this_thread::sleep_for(200ms * (1 << attempt));
  }
}

void Download(const Client &client, int fd, const std::string &model_id, const std::string &sha256,
              std::uint64_t size, Clock::time_point deadline) {
  Sha256 digest;
  std::uint64_t offset = 0;
  while (offset < size) {
    const auto response =
        RetryTransfer(client, "models.export",
                      {{"model_id", model_id}, {"offset", std::to_string(offset)}}, deadline);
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

void DownloadBundleFile(const Client &client, const std::string &sha256, std::size_t index,
                        const ModelBundleFile &entry, int fd, Clock::time_point deadline) {
  Sha256 digest;
  std::uint64_t offset = 0;
  while (offset < entry.size_bytes) {
    const auto response = RetryTransfer(
        client, "models.bundle_chunk",
        {{"sha256", sha256}, {"file", std::to_string(index)}, {"offset", std::to_string(offset)}},
        deadline);
    const auto expected =
        std::min<std::uint64_t>(entry.size_bytes - offset, kModelBundleChunkBytes);
    if (response.status != 200 || response.body.size() != expected) {
      throw ClientTransportError("Cannot download a model bundle chunk from the controller.");
    }
    digest.Update(response.body);
    Write(fd, response.body);
    offset += response.body.size();
  }
  if (digest.Hex() != entry.sha256) {
    throw ClientTransportError("A model bundle file does not match the manifest SHA-256.");
  }
}

File CreateBundleFile(int directory, const char *name) {
  File result(openat(directory, name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
  RequireIo(result.Get() >= 0, "Cannot create a file for the cached model directory.");
  return result;
}

void SealBundleFile(int fd) {
  RequireIo(fchmod(fd, 0444) == 0, "Cannot set permissions on the cached model bundle file.");
  RequireIo(fsync(fd) == 0, "Cannot flush the cached model bundle file.");
}

}  // namespace

bool HasCachedModel(const std::string &sha256, std::uint64_t size_bytes,
                    const std::filesystem::path &directory) {
  if (!IsDigest(sha256) || !size_bytes) {
    throw ClientRequestError("The cached model identity or size is invalid.");
  }
  const File root(OpenCacheDirectory(directory));
  const auto cached = OpenModel(root.Get(), sha256 + ".gguf");
  return cached && static_cast<std::uint64_t>(Status(cached->Get()).st_size) == size_bytes;
}

ModelCacheLease AcquireCachedModel(const Client *client, const std::string &model_id,
                                   const std::string &sha256, std::uint64_t size_bytes,
                                   const std::filesystem::path &directory,
                                   std::uint64_t max_cache_bytes,
                                   const DigestProvider &protected_digests) {
  if (!IsDigest(sha256)) {
    throw ClientRequestError("Use a lowercase SHA-256 for the model file.");
  }
  if ((client && (model_id.empty() || model_id.size() > 128)) || !size_bytes ||
      size_bytes > max_cache_bytes) {
    throw ClientRequestError("The model cache parameters are invalid or exceed the cache quota.");
  }

  const auto deadline = Clock::now() + kCacheTimeout;
  const File root(OpenCacheDirectory(directory));
  const File lock(openat(root.Get(), ".naim-model.lock",
                         O_RDWR | O_CREAT | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW, 0600));
  RequireIo(lock.Get() >= 0, "Cannot open the model cache lock.");
  RequirePrivateFile(Status(lock.Get()));
  LockCache(lock.Get(), deadline);
  RemoveInterruptedDownload(root.Get());
  RemoveInterruptedBundle(root.Get());

  const auto name = sha256 + ".gguf";
  auto cached = OpenModel(root.Get(), name);
  if (cached && IsVerified(cached->Get(), sha256, size_bytes, deadline)) {
    return Lease(cached, false, 0);
  }
  if (!client) {
    return {};
  }
  if (cached) {
    if (!TryExclusiveLock(cached->Get()) ||
        (protected_digests && IsProtected(protected_digests(), name))) {
      throw ClientRequestError("Cannot replace an invalid cached model while it is in use.");
    }
    RequireIo(unlinkat(root.Get(), name.c_str(), 0) == 0,
              "Cannot remove the invalid cached model.");
    cached.reset();
  }

  const auto evicted = MakeSpace(root.Get(), max_cache_bytes, size_bytes, protected_digests);
  File staging(
      openat(root.Get(), kStaging, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
  RequireIo(staging.Get() >= 0, "Cannot create a file for the model download.");
  try {
    const auto output = std::make_shared<File>(std::move(staging));
    Download(*client, output->Get(), model_id, sha256, size_bytes, deadline);
    // The inference container can use a different UID. The private directory
    // controls access on the host. Docker mounts the final file read-only.
    RequireIo(fchmod(output->Get(), 0444) == 0, "Cannot set permissions on the cached model.");
    auto lease = Lease(output, true, evicted);
    RequireIo(fsync(output->Get()) == 0, "Cannot flush the cached model.");
    RequireIo(renameat(root.Get(), kStaging, root.Get(), name.c_str()) == 0,
              "Cannot publish the cached model.");
    RequireIo(fsync(root.Get()) == 0, "Cannot flush the model cache directory.");
    return lease;
  } catch (...) {
    unlinkat(root.Get(), kStaging, 0);
    throw;
  }
}

bool HasCachedModelBundle(const std::string &sha256, std::uint64_t size_bytes,
                          const std::filesystem::path &directory) {
  if (!IsDigest(sha256) || !size_bytes) {
    throw ClientRequestError("The cached model bundle identity or size is invalid.");
  }
  const File root(OpenCacheDirectory(directory));
  const auto cached = OpenCacheBundle(root.Get(), "bundle-" + sha256);
  if (!cached) {
    return false;
  }
  if (flock(cached->Get(), LOCK_SH | LOCK_NB) != 0) {
    RequireIo(errno == EWOULDBLOCK || errno == EINTR, "Cannot pin the cached model directory.");
    return false;
  }
  return IsCompleteBundle(cached->Get(), sha256, size_bytes, false, {});
}

ModelCacheLease AcquireCachedModelBundle(const Client *client, const std::string &model_id,
                                         const std::string &sha256, std::uint64_t size_bytes,
                                         const std::filesystem::path &directory,
                                         std::uint64_t max_cache_bytes,
                                         const DigestProvider &protected_digests) {
  if (!IsDigest(sha256) || (client && (model_id.empty() || model_id.size() > 128)) || !size_bytes ||
      size_bytes > max_cache_bytes) {
    throw ClientRequestError("The bundle cache settings are invalid or exceed the cache quota.");
  }
  const auto deadline = Clock::now() + kCacheTimeout;
  const File root(OpenCacheDirectory(directory));
  const File lock(openat(root.Get(), ".naim-model.lock",
                         O_RDWR | O_CREAT | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW, 0600));
  RequireIo(lock.Get() >= 0, "Cannot open the model cache lock.");
  RequirePrivateFile(Status(lock.Get()));
  LockCache(lock.Get(), deadline);
  RemoveInterruptedDownload(root.Get());
  RemoveInterruptedBundle(root.Get());

  const auto name = "bundle-" + sha256;
  auto cached = OpenCacheBundle(root.Get(), name);
  if (cached && IsCompleteBundle(cached->Get(), sha256, size_bytes, true, deadline)) {
    return Lease(cached, false, 0);
  }
  if (!client) {
    return {};
  }

  const auto response =
      RetryTransfer(*client, "models.bundle_manifest", {{"model_id", model_id}}, deadline);
  const auto manifest =
      response.status == 200 ? PinnedManifest(response.body, sha256, size_bytes) : std::nullopt;
  if (!manifest) {
    throw ClientTransportError("The model export manifest does not match the pinned bundle.");
  }
  if (cached) {
    if (!TryExclusiveLock(cached->Get()) ||
        (protected_digests && IsProtected(protected_digests(), name))) {
      throw ClientRequestError("Cannot replace an invalid cached bundle while it is in use.");
    }
    RemoveCacheBundle(root.Get(), cached->Get(), name);
    cached.reset();
  }

  const auto evicted = MakeSpace(root.Get(), max_cache_bytes, size_bytes, protected_digests);
  RequireIo(mkdirat(root.Get(), kStagingBundle, 0700) == 0,
            "Cannot create the staging directory for a model bundle.");
  const auto staging = OpenCacheBundle(root.Get(), kStagingBundle);
  RequireIo(static_cast<bool>(staging), "Cannot open the staging directory for a model bundle.");
  try {
    for (std::size_t index = 0; index < manifest->files.size(); ++index) {
      const auto &entry = manifest->files[index];
      const auto output = CreateBundleFile(staging->Get(), entry.name.c_str());
      DownloadBundleFile(*client, sha256, index, entry, output.Get(), deadline);
      if (entry.name == kModelBundleIndex) {
        const auto weights = ReadSmallFile(output.Get(), kMaxBundleIndexBytes);
        if (!weights || !IsValidModelBundleIndex(*weights, *manifest)) {
          throw ClientTransportError("The model bundle has an invalid safetensors index.");
        }
      }
      SealBundleFile(output.Get());
    }
    const auto file = CreateBundleFile(staging->Get(), kModelBundleManifest);
    Write(file.Get(), response.body);
    SealBundleFile(file.Get());
    // Docker mounts the final directory read-only inside the model container.
    RequireIo(fchmod(staging->Get(), 0755) == 0, "Cannot set permissions on a model bundle.");
    auto lease = Lease(staging, true, evicted);
    RequireIo(fsync(staging->Get()) == 0, "Cannot flush the staged model directory.");
    RequireIo(renameat(root.Get(), kStagingBundle, root.Get(), name.c_str()) == 0,
              "Cannot publish the cached model directory.");
    RequireIo(fsync(root.Get()) == 0, "Cannot flush the model cache directory.");
    return lease;
  } catch (...) {
    try {
      RemoveInterruptedBundle(root.Get());
    } catch (const std::exception &) {
      // The next miss attempts cleanup again. Keep the error that stopped this download.
    }
    throw;
  }
}

#else

bool HasCachedModelBundle(const std::string &, std::uint64_t, const std::filesystem::path &) {
  throw ClientRequestError("The local model cache requires Linux.");
}

ModelCacheLease AcquireCachedModelBundle(const Client *, const std::string &, const std::string &,
                                         std::uint64_t, const std::filesystem::path &,
                                         std::uint64_t,
                                         const std::function<std::vector<std::string>()> &) {
  throw ClientRequestError("The local model cache requires Linux.");
}

bool HasCachedModel(const std::string &, std::uint64_t, const std::filesystem::path &) {
  throw ClientRequestError("The local model cache requires Linux.");
}

ModelCacheLease AcquireCachedModel(const Client *, const std::string &, const std::string &,
                                   std::uint64_t, const std::filesystem::path &, std::uint64_t,
                                   const std::function<std::vector<std::string>()> &) {
  throw ClientRequestError("The local model cache requires Linux.");
}

#endif

}  // namespace naim::client
