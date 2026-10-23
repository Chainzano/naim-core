#include "app/hostd_training_file_cache.h"
#include "naim/security/crypto_utils.h"
#include "state_apply/hostd_training_paths.h"
#include <algorithm>
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace naim::hostd {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
class FileLock {
public:
  explicit FileLock(const fs::path &path, bool wait = true) {
    fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (fd_ < 0)
      throw std::runtime_error("Cannot open the Training cache lock.");
    if (::flock(fd_, LOCK_EX | (wait ? 0 : LOCK_NB)) != 0) {
      ::close(fd_);
      fd_ = -1;
      if (wait)
        throw std::runtime_error("Cannot lock the Training cache.");
    }
  }
  ~FileLock() {
    if (fd_ >= 0) {
      ::flock(fd_, LOCK_UN);
      ::close(fd_);
    }
  }
  FileLock(const FileLock &) = delete;
  FileLock &operator=(const FileLock &) = delete;
  bool held() const { return fd_ >= 0; }

private:
  int fd_ = -1;
};
bool Digest(const std::string &value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}
fs::path Root(const std::string &storage) {
  return fs::path(storage) / "training/cache/files";
}
bool Checked(const fs::path &path, const std::string &sha,
             std::uintmax_t size) {
  return !fs::is_symlink(path) && fs::is_regular_file(path) &&
         fs::file_size(path) == size &&
         naim::ComputeFileSha256Hex(path.string()) == sha;
}
void Evict(const fs::path &root, std::uintmax_t required,
           const std::set<std::string> &selected) {
  FileLock maintenance(root / "maintenance.lock", false);
  if (!maintenance.held())
    return;
  std::vector<fs::directory_entry> candidates;
  for (const auto &entry : fs::directory_iterator(root))
    if (!entry.is_symlink() && entry.is_directory() &&
        Digest(entry.path().filename().string()) &&
        !selected.contains(entry.path().filename().string()))
      candidates.push_back(entry);
  std::sort(
      candidates.begin(), candidates.end(), [](const auto &a, const auto &b) {
        return fs::last_write_time(a.path()) < fs::last_write_time(b.path());
      });
  for (const auto &entry : candidates) {
    if (fs::space(root).available >= required)
      break;
    FileLock lock(root / (entry.path().filename().string() + ".lock"), false);
    const auto file = entry.path() / "payload";
    if (!lock.held())
      continue;
    if (fs::is_regular_file(file) && !fs::is_symlink(file) &&
        fs::hard_link_count(file) == 1)
      fs::remove(
          file); // Other links pin active and recoverable assignment views.
    const auto partial = entry.path() / "payload.partial";
    if (fs::is_regular_file(partial) && !fs::is_symlink(partial) &&
        fs::hard_link_count(partial) == 1)
      fs::remove(partial); // No active transfer holds this digest lock.
    std::error_code error;
    fs::remove(entry.path(), error);
  }
}
} // namespace

void AcquireTrainingCachedFiles(
    const Json &job, const std::string &node,
    const std::vector<naim::storage::BatchFile> &files,
    const TrainingFileAcquirer &acquire, const TrainingBatchAcquirer &batch) {
  const auto &context = job.at("_training_path_context");
  const TrainingPaths paths(context);
  const auto root = Root(context.at("storage_root").get<std::string>());
  paths.ValidateOutput(root);
  if (fs::weakly_canonical(root) != fs::absolute(root).lexically_normal())
    throw std::runtime_error("The Training cache must not use symbolic links.");
  fs::create_directories(root);
  std::map<std::string, naim::storage::BatchFile> unique;
  std::set<std::string> selected;
  for (const auto &file : files) {
    if (!Digest(file.sha256))
      throw std::runtime_error("The cache needs a file SHA-256.");
    paths.ValidateOutput(file.source);
    const auto [it, inserted] = unique.emplace(file.sha256, file);
    if (!inserted && it->second.size_bytes != file.size_bytes)
      throw std::runtime_error("The same cache file has conflicting sizes.");
    selected.insert(file.sha256);
  }
  std::uintmax_t missing = 0;
  for (const auto &[sha, file] : unique)
    if (!fs::exists(root / sha / "payload"))
      missing += file.size_bytes;
  const auto reserve = job.at("training_config")
                           .value("storage_reserve_bytes", std::uintmax_t{0});
  Evict(root, missing + reserve, selected);
  // Acquire locks in digest order so concurrent batches cannot deadlock.
  std::vector<std::unique_ptr<FileLock>> locks;
  std::vector<naim::storage::BatchFile> pending;
  for (const auto &[sha, file] : unique) {
    locks.push_back(std::make_unique<FileLock>(root / (sha + ".lock")));
    const auto directory = root / sha;
    paths.ValidateOutput(directory);
    if (fs::weakly_canonical(directory) !=
        fs::absolute(directory).lexically_normal())
      throw std::runtime_error(
          "A Training cache directory is a symbolic link.");
    fs::create_directories(directory);
    if (fs::is_symlink(directory / "payload.partial"))
      throw std::runtime_error("A Training cache download is a symbolic link.");
    const auto payload = directory / "payload";
    if (!Checked(payload, sha, file.size_bytes)) {
      if (fs::exists(payload) && fs::hard_link_count(payload) > 1)
        throw std::runtime_error("A pinned Training cache file changed. Keep "
                                 "its consumers for inspection.");
      fs::remove(payload);
      pending.push_back({directory / "payload.partial", file.relative_path, sha,
                         file.size_bytes});
    }
  }
  if (batch && !pending.empty())
    batch(node, pending);
  else
    for (const auto &file : pending)
      acquire(node, file.relative_path, file.source, file.sha256);
  for (const auto &file : pending) {
    if (!Checked(file.source, file.sha256, file.size_bytes))
      throw std::runtime_error(
          "The Training cache download is incomplete or changed.");
    fs::rename(file.source, root / file.sha256 / "payload");
  }
  for (const auto &file : files) {
    const auto cached = root / file.sha256 / "payload";
    fs::create_directories(file.source.parent_path());
    if (fs::exists(file.source)) {
      if (!Checked(file.source, file.sha256, file.size_bytes))
        throw std::runtime_error(
            "The Training input view differs from its checked cache.");
    } else {
      std::error_code error;
      fs::create_hard_link(cached, file.source, error);
      if (error)
        throw std::runtime_error(
            "The Training cache and workspace need the same filesystem: " +
            error.message());
    }
    fs::last_write_time(cached.parent_path(), fs::file_time_type::clock::now());
  }
}

Json TrainingFileCacheUsage(const std::string &storage) {
  // Observation can run frequently. Scan at most once per minute per root.
  static std::mutex mutex;
  static std::map<std::string,
                  std::pair<std::chrono::steady_clock::time_point, Json>>
      saved;
  std::lock_guard<std::mutex> guard(mutex);
  auto &entry = saved[storage];
  const auto now = std::chrono::steady_clock::now();
  if (!entry.second.is_null() && now - entry.first < std::chrono::minutes(1))
    return entry.second;
  std::set<std::pair<std::uintmax_t, std::uintmax_t>> measured_inodes;
  Json result = {{"logical_bytes", 0ULL},
                 {"allocated_bytes", 0ULL},
                 {"reclaimable_bytes", 0ULL},
                 {"files", 0}};
  const auto root = Root(storage);
  std::error_code error;
  if (fs::is_directory(root, error) && !fs::is_symlink(root))
    for (fs::directory_iterator it(root, error), end; !error && it != end;
         it.increment(error)) {
      if (!Digest(it->path().filename().string()) || it->is_symlink())
        continue;
      struct stat state{};
      if (::lstat((it->path() / "payload").c_str(), &state) ||
          !S_ISREG(state.st_mode))
        continue;
      result["logical_bytes"] =
          result["logical_bytes"].get<std::uintmax_t>() + state.st_size;
      const auto allocated = static_cast<std::uintmax_t>(state.st_blocks) * 512;
      measured_inodes.emplace(state.st_dev, state.st_ino);
      result["allocated_bytes"] =
          result["allocated_bytes"].get<std::uintmax_t>() + allocated;
      if (state.st_nlink == 1)
        result["reclaimable_bytes"] =
            result["reclaimable_bytes"].get<std::uintmax_t>() + allocated;
      result["files"] = result["files"].get<int>() + 1;
    }
  result["workspace_allocated_bytes"] = 0ULL;
  result["workspace_logical_bytes"] = 0ULL;
  result["workspace_complete"] = true;
  const auto workspaces = fs::path(storage) / "training/workflows";
  std::error_code scan_error;
  if (fs::is_directory(workspaces, scan_error) && !fs::is_symlink(workspaces)) {
    std::size_t visited = 0;
    for (fs::recursive_directory_iterator
             it(workspaces, fs::directory_options::skip_permission_denied,
                scan_error),
         end;
         !scan_error && it != end; it.increment(scan_error)) {
      if (++visited > 1000000) {
        result["workspace_complete"] = false;
        break;
      }
      struct stat state{};
      if (::lstat(it->path().c_str(), &state)) {
        result["workspace_complete"] = false;
        continue;
      }
      if (!S_ISREG(state.st_mode))
        continue;
      result["workspace_logical_bytes"] =
          result["workspace_logical_bytes"].get<std::uintmax_t>() +
          state.st_size;
      if (measured_inodes.emplace(state.st_dev, state.st_ino).second)
        result["workspace_allocated_bytes"] =
            result["workspace_allocated_bytes"].get<std::uintmax_t>() +
            static_cast<std::uintmax_t>(state.st_blocks) * 512;
    }
    if (scan_error)
      result["workspace_complete"] = false;
  }
  result["measured_at_ms"] =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  result["available_versions"] = Json::array();
  const auto versions = fs::path(storage) / "training/cache/versions";
  if (fs::is_directory(versions, error) && !fs::is_symlink(versions))
    for (fs::directory_iterator it(versions, error), end;
         !error && it != end && result["available_versions"].size() < 4096;
         it.increment(error)) {
      if (it->is_symlink() || !it->is_regular_file() ||
          it->file_size() > 512ULL * 1024 * 1024 ||
          !Digest(it->path().stem().string()))
        continue;
      try {
        std::ifstream input(it->path());
        Json version;
        input >> version;
        bool complete = version.at("sha256") == it->path().stem().string();
        for (const auto &file : version.at("files")) {
          const auto sha = file.at("sha256").get<std::string>();
          if (!Digest(sha)) {
            complete = false;
            break;
          }
          if (file.at("size_bytes") == 0)
            continue;
          const auto cached = root / sha / "payload";
          std::error_code check;
          if (fs::is_symlink(cached) || !fs::is_regular_file(cached, check) ||
              check ||
              fs::file_size(cached, check) !=
                  file.at("size_bytes").get<std::uintmax_t>() ||
              check) {
            complete = false;
            break;
          }
        }
        if (complete)
          result["available_versions"].push_back(version.at("sha256"));
      } catch (const std::exception
                   &) { /* An incomplete index is not a cache hit. */
      }
    }
  result["complete"] = !error;
  entry = {now, result};
  return result;
}
} // namespace naim::hostd
