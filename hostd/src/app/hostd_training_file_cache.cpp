#include "naim/host/app/hostd_training_file_cache.h"

#if defined(_WIN32)
#include <stdexcept>

namespace naim::hostd {

void AcquireTrainingCachedFiles(
    const nlohmann::json &, const std::string &,
    const std::vector<naim::storage::BatchFile> &,
    const TrainingFileAcquirer &, const TrainingBatchAcquirer &,
    const std::function<bool()> &,
    const std::function<void(std::uintmax_t, std::uintmax_t)> &) {
  throw std::runtime_error("Training file cache requires a POSIX host.");
}

nlohmann::json TrimTrainingFileCache(const nlohmann::json &,
                                     const std::function<bool()> &) {
  throw std::runtime_error("Training file cache requires a POSIX host.");
}

nlohmann::json TrainingFileCacheUsage(const std::string &) {
  return nlohmann::json::object();
}

} // namespace naim::hostd
#else
#include "naim/host/state_apply/hostd_training_paths.h"
#include "naim/host/state_apply/hostd_training_storage.h"
#include "naim/security/crypto_utils.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>

namespace naim::hostd {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
class FileLock {
public:
  explicit FileLock(const fs::path &path, bool wait = true,
                    const std::function<bool()> &may_continue = {}) {
    fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd_ < 0)
      throw std::system_error(errno, std::generic_category(),
                              "Cannot open the Training cache lock " +
                                  path.string());
    while (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
      const auto error = errno;
      if (!wait) {
        ::close(fd_);
        fd_ = -1;
        return;
      }
      if ((error != EWOULDBLOCK && error != EAGAIN && error != EINTR) ||
          (may_continue && !may_continue())) {
        ::close(fd_);
        fd_ = -1;
        throw std::runtime_error("The Training cache lock is unavailable or "
                                 "preparation was stopped.");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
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
// Match the input downloader's cutoff for resumable chunks.
// Called with the digest lock held.
bool RecoverSmallBatchPartial(const naim::storage::BatchFile &file,
                              const fs::path &partial,
                              const fs::path &payload) {
  struct stat existing{};
  if (::lstat(partial.c_str(), &existing) != 0) {
    if (errno == ENOENT)
      return false;
    throw std::system_error(errno, std::generic_category(),
                            "Cannot inspect a Training cache download");
  }
  if (!S_ISREG(existing.st_mode) || existing.st_uid != ::geteuid())
    throw std::runtime_error(
        "The Training cache download is not an owned regular file.");
  if (Checked(partial, file.sha256, file.size_bytes)) {
    fs::rename(partial, payload);
    return true;
  }
  if (existing.st_nlink != 1)
    throw std::runtime_error(
        "A pinned Training cache download changed. Keep its links for inspection.");
  if (::unlink(partial.c_str()) != 0)
    throw std::system_error(errno, std::generic_category(),
                            "Cannot remove an interrupted Training cache download");
  return false;
}

// Returns the number of removed files.
std::uintmax_t Evict(const fs::path &root, std::uintmax_t required,
                     const std::set<std::string> &selected,
                     const std::function<bool()> &may_continue = {}) {
  std::uintmax_t removed = 0;
  if (fs::space(root).available >= required)
    return removed;
  FileLock maintenance(root / "maintenance.lock", false);
  if (!maintenance.held())
    return removed;
  // Read each time once. A large cache has hundreds of thousands of entries.
  std::vector<std::pair<fs::file_time_type, fs::directory_entry>> candidates;
  for (const auto &entry : fs::directory_iterator(root))
    if (!entry.is_symlink() && entry.is_directory() &&
        Digest(entry.path().filename().string()) &&
        !selected.contains(entry.path().filename().string()))
      candidates.emplace_back(fs::last_write_time(entry.path()), entry);
  std::sort(candidates.begin(), candidates.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  for (const auto &[time, entry] : candidates) {
    if (may_continue && !may_continue())
      throw std::runtime_error("Training cache maintenance was stopped.");
    if (fs::space(root).available >= required)
      break;
    FileLock lock(root / (entry.path().filename().string() + ".lock"), false);
    const auto file = entry.path() / "payload";
    if (!lock.held())
      continue;
    if (fs::is_regular_file(file) && !fs::is_symlink(file) &&
        fs::hard_link_count(file) == 1)
      removed += fs::remove(
          file); // Other links pin active and recoverable assignment views.
    const auto partial = entry.path() / "payload.partial";
    if (fs::is_regular_file(partial) && !fs::is_symlink(partial) &&
        fs::hard_link_count(partial) == 1)
      removed +=
          fs::remove(partial); // No active transfer holds this digest lock.
    std::error_code error;
    fs::remove(entry.path(), error);
  }
  return removed;
}
} // namespace

void AcquireTrainingCachedFiles(
    const Json &job, const std::string &node,
    const std::vector<naim::storage::BatchFile> &files,
    const TrainingFileAcquirer &acquire, const TrainingBatchAcquirer &batch,
    const std::function<bool()> &may_continue,
    const std::function<void(std::uintmax_t, std::uintmax_t)> &on_wait) {
  const auto &context = job.at("_training_path_context");
  const TrainingPaths paths(context);
  const auto root = Root(context.at("storage_root").get<std::string>());
  paths.ValidateOutput(root);
  if (fs::weakly_canonical(root) != fs::absolute(root).lexically_normal())
    throw std::runtime_error("The Training cache must not use symbolic links.");
  fs::create_directories(root);
  std::map<std::string, std::vector<const naim::storage::BatchFile *>> unique;
  std::set<std::string> selected;
  for (const auto &file : files) {
    if (!Digest(file.sha256))
      throw std::runtime_error("The cache needs a file SHA-256.");
    paths.ValidateOutput(file.source);
    auto &views = unique[file.sha256];
    if (!views.empty() && views.front()->size_bytes != file.size_bytes)
      throw std::runtime_error("The same cache file has conflicting sizes.");
    views.push_back(&file);
    selected.insert(file.sha256);
  }
  const auto required = [&] {
    std::uintmax_t missing = 0;
    if (node != job.value("node_name", std::string{}))
      for (const auto &[sha, views] : unique)
        if (!fs::is_regular_file(root / sha / "payload"))
          missing += views.front()->size_bytes;
    return missing + job.at("training_config")
                         .value("storage_reserve_bytes", std::uintmax_t{0});
  };
  // A stopped batch may already occupy the space counted as missing.
  // Recover those members before evicting other jobs or waiting for space.
  auto needed_bytes = required();
  if (batch && fs::space(root).available < needed_bytes) {
    for (const auto &[sha, views] : unique) {
      if (views.front()->size_bytes > naim::storage::kDownloadPayloadLimit)
        continue;
      const auto directory = root / sha;
      const auto partial = directory / "payload.partial";
      if (fs::is_symlink(directory) || !fs::exists(fs::symlink_status(partial)))
        continue;
      FileLock lock(root / (sha + ".lock"), true, may_continue);
      paths.ValidateOutput(directory);
      if (fs::is_symlink(directory))
        throw std::runtime_error("A Training cache directory is a symbolic link.");
      const auto payload = directory / "payload";
      if (!fs::exists(payload) && !fs::is_symlink(payload))
        RecoverSmallBatchPartial(*views.front(), partial, payload);
    }
    needed_bytes = required();
  }
  Evict(root, needed_bytes, selected, may_continue);
  // Check actual cache misses before writing, not only after preparation.
  // Another consumer can finish the same transfer while this one waits.
  WaitForTrainingStorageSpace(
      1,
      [&] {
        const auto free = fs::space(root).available;
        const auto needed = required();
        if (free < needed && on_wait)
          on_wait(free, needed);
        return free >= needed ? std::uintmax_t{1} : std::uintmax_t{0};
      },
      may_continue ? may_continue : std::function<bool()>([] { return true; }),
      [](std::uintmax_t, std::uintmax_t) {});
  // Bound locks by both the transfer batch and the worker's descriptor limit.
  // Leave half the unused descriptors for streams, sockets and runtime work.
  auto lock_limit = naim::storage::BatchLimits::FromEnvironment().files;
  struct rlimit descriptors{};
  if (::getrlimit(RLIMIT_NOFILE, &descriptors) != 0)
    throw std::system_error(errno, std::generic_category(),
                            "Cannot read the Training file descriptor limit");
  if (descriptors.rlim_cur != RLIM_INFINITY) {
    const auto directory =
        fs::is_directory("/proc/self/fd") ? "/proc/self/fd" : "/dev/fd";
    const auto used = static_cast<rlim_t>(std::distance(
        fs::directory_iterator(directory), fs::directory_iterator{}));
    if (used >= descriptors.rlim_cur)
      throw std::runtime_error(
          "The Training cache needs free file descriptors.");
    lock_limit = std::min<rlim_t>(
        lock_limit, std::max<rlim_t>(1, (descriptors.rlim_cur - used) / 2));
  }
  auto next = unique.begin();
  while (next != unique.end()) {
    if (may_continue && !may_continue())
      throw std::runtime_error("Training input preparation was stopped.");
    const auto begin = next;
    std::vector<std::unique_ptr<FileLock>> locks;
    std::vector<naim::storage::BatchFile> pending;
    // Every batch keeps digest order. No locks survive into the next batch.
    for (; next != unique.end() && locks.size() < lock_limit; ++next) {
      const auto &[sha, views] = *next;
      const auto &file = *views.front();
      locks.push_back(std::make_unique<FileLock>(root / (sha + ".lock"), true,
                                                 may_continue));
      const auto directory = root / sha;
      paths.ValidateOutput(directory);
      if (fs::weakly_canonical(directory) !=
          fs::absolute(directory).lexically_normal())
        throw std::runtime_error(
            "A Training cache directory is a symbolic link.");
      fs::create_directories(directory);
      const auto partial = directory / "payload.partial";
      if (fs::is_symlink(partial))
        throw std::runtime_error(
            "A Training cache download is a symbolic link.");
      const auto payload = directory / "payload";
      if (!Checked(payload, sha, file.size_bytes)) {
        if (fs::exists(payload) && fs::hard_link_count(payload) > 1)
          throw std::runtime_error("A pinned Training cache file changed. Keep "
                                   "its consumers for inspection.");
        fs::remove(payload);
        if (batch && file.size_bytes <= naim::storage::kDownloadPayloadLimit &&
            RecoverSmallBatchPartial(file, partial, payload))
          continue;
        pending.push_back({partial, file.relative_path, sha, file.size_bytes});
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
    // Pin all assignment views before releasing this batch's digest locks.
    for (auto entry = begin; entry != next; ++entry) {
      const auto cached = root / entry->first / "payload";
      for (const auto *view : entry->second) {
        const auto &file = *view;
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
      }
      fs::last_write_time(cached.parent_path(),
                          fs::file_time_type::clock::now());
    }
  }
}

Json TrimTrainingFileCache(const Json &payload,
                           const std::function<bool()> &may_continue) {
  if (may_continue && !may_continue())
    throw std::runtime_error("Training cache maintenance was stopped.");
  const auto &plan = payload.at("plan");
  auto unsigned_plan = plan;
  unsigned_plan.erase("trim_key");
  if (!Digest(plan.at("trim_key")) ||
      naim::ComputeSha256Hex(unsigned_plan.dump()) !=
          plan.at("trim_key").get<std::string>() ||
      !plan.at("target_free_bytes").is_number_unsigned() ||
      !plan.at("keep_versions").is_array() ||
      plan.at("keep_versions").size() > 4096)
    throw std::runtime_error("Use a bounded Controller cache trim plan.");
  const auto &context = payload.at("_training_path_context");
  const TrainingPaths paths(context);
  const auto storage = context.at("storage_root").get<std::string>();
  const auto root = Root(storage);
  paths.ValidateOutput(root);
  if (fs::weakly_canonical(root) != fs::absolute(root).lexically_normal())
    throw std::runtime_error("The Training cache must not use symbolic links.");
  const auto before = fs::space(storage).available;
  const auto target = plan.at("target_free_bytes").get<std::uintmax_t>();
  if (target > fs::space(storage).capacity)
    throw std::runtime_error(
        "The cache trim target exceeds filesystem capacity.");
  std::set<std::string> selected;
  for (const auto &sha : plan.at("keep_versions")) {
    if (!sha.is_string() || !Digest(sha))
      throw std::runtime_error(
          "The cache trim needs checked version identities.");
    const auto manifest = fs::path(storage) / "training/cache/versions" /
                          (sha.get<std::string>() + ".json");
    paths.ValidateOutput(manifest);
    if (!fs::exists(manifest))
      continue;
    if (fs::is_symlink(manifest) || !fs::is_regular_file(manifest) ||
        fs::file_size(manifest) > 512ULL * 1024 * 1024)
      throw std::runtime_error("The cache version index is invalid.");
    std::ifstream input(manifest);
    Json version;
    input >> version;
    if (version.at("sha256") != sha)
      throw std::runtime_error("The cache version index changed.");
    for (const auto &file : version.at("files")) {
      if (!Digest(file.at("sha256")))
        throw std::runtime_error("The cache member needs a file checksum.");
      selected.insert(file.at("sha256"));
    }
  }
  const auto removed = fs::is_directory(root)
                           ? Evict(root, target, selected, may_continue)
                           : std::uintmax_t{0};
  const auto after = fs::space(storage).available;
  return {{"trim_key", plan.at("trim_key")}, {"complete", true},
          {"target_met", after >= target},   {"free_bytes_before", before},
          {"free_bytes_after", after},       {"target_free_bytes", target},
          {"removed_files", removed}};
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
          !S_ISREG(state.st_mode)) {
        // A trim also removes an unlinked download that did not finish.
        if (!::lstat((it->path() / "payload.partial").c_str(), &state) &&
            S_ISREG(state.st_mode) && state.st_nlink == 1)
          result["reclaimable_bytes"] =
              result["reclaimable_bytes"].get<std::uintmax_t>() +
              static_cast<std::uintmax_t>(state.st_blocks) * 512;
        continue;
      }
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
#endif
