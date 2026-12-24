#include "naim/storage/file_batch.h"
#include "naim/security/crypto_utils.h"

#include <algorithm>
#include <archive.h>
#include <archive_entry.h>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <sodium.h>
#include <sqlite3.h>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#endif

namespace naim::storage {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
constexpr std::uintmax_t max_archive =
    256ULL * 1024 * 1024 + 8ULL * 1024 * 1024;
std::array<std::mutex, 64> session_locks;
std::mutex import_lock;
void Require(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}
bool Digest(const std::string &sha) {
  return sha.size() == 64 && std::all_of(sha.begin(), sha.end(), [](char c) {
           return (c >= 'a' && c <= 'f') || (c >= '0' && c <= '9');
         });
}
fs::path Relative(const std::string &text) {
  const fs::path p(text);
  Require(!text.empty() && !p.is_absolute() &&
              p.lexically_normal().generic_string() == text &&
              text.find('\0') == std::string::npos &&
              text.find('\\') == std::string::npos,
          "The batch file path is invalid.");
  for (const auto &part : p)
    Require(part != "." && part != "..", "The batch file path leaves storage.");
  return p;
}
fs::path Under(const fs::path &root, const std::string &relative,
               fs::file_status *target_status = nullptr) {
  auto p = root;
  fs::file_status status;
  for (const auto &part : Relative(relative)) {
    p /= part;
    status = fs::symlink_status(p);
    Require(!fs::is_symlink(status),
            "A batch file path contains a symbolic link.");
  }
  if (target_status)
    *target_status = status;
  return p;
}
void CheckStateFile(const fs::path &path) {
  Require(fs::is_regular_file(fs::symlink_status(path)) &&
              fs::file_size(path) <= 8 * 1024 * 1024,
          "The batch session metadata is missing or too large.");
}
Json Load(const fs::path &path) {
  CheckStateFile(path);
  std::ifstream input(path);
  Json value;
  input >> value;
  return value;
}
void Save(const fs::path &path, const Json &value) {
  std::ofstream output(path.string() + ".tmp", std::ios::binary);
  output << value.dump();
  output.close();
  Require(bool(output), "The batch session could not be saved.");
  fs::rename(path.string() + ".tmp", path);
}
bool Matches(const fs::path &path, fs::file_status status,
             std::uintmax_t size, const std::string &sha) {
  return fs::is_regular_file(status) && fs::file_size(path) == size &&
         naim::ComputeFileSha256Hex(path.string()) == sha;
}
bool Matches(const fs::path &path, const Json &file) {
  return Matches(path, fs::symlink_status(path),
                 file.at("size_bytes").get<std::uintmax_t>(),
                 file.at("sha256").get_ref<const std::string &>());
}
std::error_code PublishMember(const fs::path &source, const fs::path &target) {
#if defined(__linux__) && defined(RENAME_NOREPLACE)
  // Move the checked private inode in one operation. An existing destination
  // is checked by the caller. A retry can extract the retained archive again.
  if (::renameat2(AT_FDCWD, source.c_str(), AT_FDCWD, target.c_str(),
                  RENAME_NOREPLACE) == 0)
    return {};
  const int error = errno;
  if (error != ENOSYS && error != EINVAL && error != EOPNOTSUPP)
    return {error, std::generic_category()};
#endif
  std::error_code link_error;
  fs::create_hard_link(source, target, link_error);
  return link_error;
}
class Index {
public:
  explicit Index(const fs::path &root) : Index() {
    Require(
        sqlite3_open((root / ".naim-transfers/index.sqlite").string().c_str(),
                     &db_) == SQLITE_OK,
        "The storage content index could not be opened.");
    sqlite3_busy_timeout(db_, 30000);
    // Concurrent first opens can both hold a read lock during the switch
    // to WAL. SQLite cannot resolve this lock upgrade with busy_timeout.
    {
      static std::array<std::mutex, 64> wal_locks;
      std::lock_guard lock(wal_locks[fs::hash_value(root) % wal_locks.size()]);
      Exec("PRAGMA journal_mode=WAL");
    }
    Exec("CREATE TABLE IF NOT EXISTS files(sha TEXT NOT NULL,size INTEGER NOT "
         "NULL,path TEXT NOT NULL,PRIMARY KEY(sha,size))");
    Exec("CREATE TABLE IF NOT EXISTS imports(identity TEXT PRIMARY KEY)");
    Require(
        sqlite3_prepare_v2(db_,
                           "SELECT path FROM files WHERE sha=?1 AND size=?2",
                           -1, &find_, nullptr) == SQLITE_OK &&
            sqlite3_prepare_v2(
                db_,
                "INSERT OR IGNORE INTO files(sha,size,path) VALUES(?1,?2,?3)",
                -1, &add_, nullptr) == SQLITE_OK,
        "The storage content queries could not be prepared.");
  }
  ~Index() {
    sqlite3_finalize(find_);
    sqlite3_finalize(add_);
    sqlite3_close(db_);
  }
  void Exec(const char *sql) {
    Require(sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) == SQLITE_OK,
            "The storage content index update failed.");
  }
  std::string Find(const Json &file) {
    auto *raw = find_;
    sqlite3_reset(raw);
    sqlite3_clear_bindings(raw);
    const auto sha = file.at("sha256").get<std::string>();
    sqlite3_bind_text(raw, 1, sha.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(raw, 2, file.at("size_bytes").get<sqlite3_int64>());
    std::string result;
    if (sqlite3_step(raw) == SQLITE_ROW)
      result = reinterpret_cast<const char *>(sqlite3_column_text(raw, 0));
    sqlite3_reset(raw);
    return result;
  }

  void Add(const Json &file, const std::string &path) {
    Add(file.at("sha256").get_ref<const std::string &>(),
        file.at("size_bytes").get<sqlite3_int64>(), path);
  }
  void Add(const std::string &sha, sqlite3_int64 size, const std::string &path) {
    auto *raw = add_;
    sqlite3_reset(raw);
    sqlite3_clear_bindings(raw);
    sqlite3_bind_text(raw, 1, sha.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(raw, 2, size);
    sqlite3_bind_text(raw, 3, path.c_str(), -1, SQLITE_TRANSIENT);
    Require(sqlite3_step(raw) == SQLITE_DONE,
            "The content index insert failed.");
  }
  void Remove(const Json &file, const std::string &path) {
    sqlite3_stmt *raw = nullptr;
    Require(sqlite3_prepare_v2(
                db_, "DELETE FROM files WHERE sha=?1 AND size=?2 AND path=?3",
                -1, &raw, nullptr) == SQLITE_OK,
            "The stale content index entry could not be removed.");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(
        raw, sqlite3_finalize);
    const auto sha = file.at("sha256").get<std::string>();
    sqlite3_bind_text(raw, 1, sha.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(raw, 2, file.at("size_bytes").get<sqlite3_int64>());
    sqlite3_bind_text(raw, 3, path.c_str(), -1, SQLITE_TRANSIENT);
    Require(sqlite3_step(raw) == SQLITE_DONE,
            "The stale content index entry could not be removed.");
  }
  void Import(const fs::path &root, const Json &sources) {
    // Controller records supply only pinned manifests. They are hints: every
    // content hit is hashed again immediately before linking the source file.
    Require(sources.is_array() && sources.size() <= 512,
            "Too many source manifests.");
    if (sources.empty())
      return;
    std::lock_guard lock(import_lock);
    for (const auto &source : sources) {
      const auto identity = naim::ComputeSha256Hex(source.dump());
      sqlite3_stmt *raw = nullptr;
      Require(sqlite3_prepare_v2(db_, "SELECT 1 FROM imports WHERE identity=?1",
                                 -1, &raw, nullptr) == SQLITE_OK,
              "The import index query failed.");
      std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> q(
          raw, sqlite3_finalize);
      sqlite3_bind_text(raw, 1, identity.c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(raw) == SQLITE_ROW)
        continue;
      try {
        auto relative = source.value("relative_root", std::string{});
        if (relative.empty())
          relative = fs::path(source.at("source_path").get<std::string>())
                         .lexically_relative(root)
                         .generic_string();
        const auto relative_path = fs::path(relative);
        if (relative_path.empty() || relative_path == "." ||
            relative_path.is_absolute() ||
            std::any_of(relative_path.begin(), relative_path.end(),
                        [](const auto &part) { return part == ".."; }))
          continue;
        fs::path base, marker;
        try {
          base = Under(root, relative);
          marker = Under(base, source.at("marker"));
        } catch (const std::runtime_error &) {
          continue;
        }
        if (!fs::is_regular_file(marker) ||
            fs::file_size(marker) > 512ULL * 1024 * 1024)
          continue;
        const auto expected = source.value("manifest_sha256", std::string{});
        if (Digest(expected) &&
            naim::ComputeFileSha256Hex(marker.string()) != expected)
          continue;
        std::ifstream in(marker);
        Json document;
        in >> document;
        if (!Digest(expected)) {
          const auto constraint_sha =
              source.value("constraint_sha256", std::string{});
          if (!Digest(constraint_sha) || !source.contains("constraint_keys") ||
              !source.at("constraint_keys").is_array() ||
              source.at("constraint_keys").size() > 64)
            continue;
          Json measured = Json::object();
          for (const auto &key : source.at("constraint_keys")) {
            if (!key.is_string() ||
                !document.contains(key.get<std::string>())) {
              measured = Json::object();
              break;
            }
            measured[key.get<std::string>()] =
                document.at(key.get<std::string>());
          }
          if (measured.empty() ||
              naim::ComputeSha256Hex(measured.dump()) != constraint_sha)
            continue;
        }
        if (!document.contains("files") || !document["files"].is_array() ||
            document["files"].size() > 1000000)
          continue;
        Exec("BEGIN IMMEDIATE");
        try {
          for (const auto &entry : document["files"]) {
            if (!entry.contains("path") || !entry.contains("sha256") ||
                !entry.contains("size_bytes") || !entry["sha256"].is_string() ||
                !Digest(entry["sha256"]) ||
                !entry["size_bytes"].is_number_integer() ||
                entry["size_bytes"] < 0)
              continue;
            const auto path = base / Relative(entry["path"]);
            Add(entry, path.lexically_relative(root).generic_string());
          }
          raw = nullptr;
          Require(sqlite3_prepare_v2(db_,
                                     "INSERT INTO imports(identity) VALUES(?1)",
                                     -1, &raw, nullptr) == SQLITE_OK,
                  "The import receipt failed.");
          std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> done(
              raw, sqlite3_finalize);
          sqlite3_bind_text(raw, 1, identity.c_str(), -1, SQLITE_TRANSIENT);
          Require(sqlite3_step(raw) == SQLITE_DONE,
                  "The import receipt failed.");
          Exec("COMMIT");
        } catch (...) {
          Exec("ROLLBACK");
          throw;
        }
      } catch (const fs::filesystem_error &) {
        // A removed native copy is not evidence of reusable content.
      } catch (const Json::exception &) {
        // An invalid optional hint cannot block a new checked publication.
      }
    }
  }

private:
  // Delegation ensures cleanup also runs if setup throws.
  Index() = default;
  Index(const Index &) = delete;
  Index &operator=(const Index &) = delete;
  sqlite3 *db_ = nullptr;
  sqlite3_stmt *find_ = nullptr;
  sqlite3_stmt *add_ = nullptr;
};
std::mutex &SessionLock(const std::string &id) {
  Require(Digest(id), "The batch identity is invalid.");
  return session_locks[std::hash<std::string>{}(id) % session_locks.size()];
}
} // namespace

BatchLimits BatchLimits::FromEnvironment() {
  BatchLimits value;
  const auto read = [](const char *name, std::uintmax_t fallback,
                       std::uintmax_t maximum) {
    const char *raw = std::getenv(name);
    if (!raw)
      return fallback;
    const std::string text(raw);
    std::size_t end = 0;
    Require(!text.empty() && std::all_of(text.begin(), text.end(),
                                         [](unsigned char c) {
                                           return c >= '0' && c <= '9';
                                         }),
            "The batch transfer limit is invalid.");
    const auto result = std::stoull(text, &end);
    Require(end == text.size() && result > 0 && result <= maximum,
            "The batch transfer limit is invalid.");
    return static_cast<std::uintmax_t>(result);
  };
  value.bytes = read("NAIM_TRANSFER_BATCH_BYTES", value.bytes, value.bytes);
  value.files = read("NAIM_TRANSFER_BATCH_FILES", value.files, value.files);
  value.channels = read("NAIM_TRANSFER_CHANNELS", value.channels, 4);
  value.publications =
      read("NAIM_TRANSFER_PUBLICATION_JOBS", value.publications, 2);
  return value;
}
Json BatchManifest(const std::vector<BatchFile> &files) {
  Json manifest{{"version", 1}, {"files", Json::array()}};
  for (const auto &file : files)
    manifest["files"].push_back({{"relative_path", file.relative_path},
                                 {"sha256", file.sha256},
                                 {"size_bytes", file.size_bytes}});
  ValidateBatchManifest(manifest);
  return manifest;
}
void ValidateBatchManifest(const Json &manifest) {
  Require(manifest.is_object() && manifest.value("version", 0) == 1 &&
              manifest.contains("files") && manifest["files"].is_array() &&
              !manifest["files"].empty() && manifest["files"].size() <= 4096 &&
              manifest.dump().size() <= 8 * 1024 * 1024,
          "The batch manifest is invalid.");
  std::set<std::string> paths;
  std::uintmax_t total = 0;
  for (const auto &file : manifest["files"]) {
    const auto path = file.at("relative_path").get<std::string>();
    (void)Relative(path);
    Require(paths.insert(path).second && file["sha256"].is_string() &&
                Digest(file["sha256"]) &&
                file["size_bytes"].is_number_integer() &&
                file["size_bytes"] >= 0,
            "The batch file metadata is invalid.");
    const auto size = file["size_bytes"].get<std::uintmax_t>();
    Require((manifest["files"].size() == 1 &&
             size <= static_cast<std::uintmax_t>(INT64_MAX)) ||
                size <= 256ULL * 1024 * 1024 - total,
            "The batch payload is too large.");
    total += size;
  }
}

namespace {

std::size_t DownloadCapacity(const std::vector<BatchFile> &files) {
  Require(!files.empty() && files.size() <= kDownloadFileLimit,
          "Invalid download batch size.");
  std::size_t total = 0;
  for (const auto &file : files) {
    Require(file.size_bytes <= kDownloadPayloadLimit - total, "Download batch too large.");
    total += static_cast<std::size_t>(file.size_bytes);
  }
  // USTAR header and padding per entry plus end markers and final block.
  return total + files.size() * 1024 + 1024 + 10240;
}

template <class Open>
void WriteArchive(const std::vector<BatchFile> &files,
                  const std::function<void()> &check, Open open) {
  (void)BatchManifest(files);
  Require(files.size() != 1 || files.front().size_bytes <= 256ULL * 1024 * 1024,
          "Use direct chunks for a large file after checking storage reuse.");
  std::unique_ptr<archive, decltype(&archive_write_free)> writer(
      archive_write_new(), archive_write_free);
  Require(bool(writer), "The batch archive writer could not be created.");
  Require(archive_write_set_format_ustar(writer.get()) == ARCHIVE_OK &&
              open(writer.get()) == ARCHIVE_OK,
          "The batch archive could not be opened.");
  std::vector<char> buffer(1024 * 1024);
  for (std::size_t i = 0; i < files.size(); ++i) {
    if (check)
      check();
    const auto &file = files[i];
    Require(fs::is_regular_file(fs::symlink_status(file.source)) &&
                fs::file_size(file.source) == file.size_bytes,
            "A batch source file changed.");
    std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(
        archive_entry_new(), archive_entry_free);
    archive_entry_set_pathname(entry.get(), std::to_string(i).c_str());
    archive_entry_set_filetype(entry.get(), AE_IFREG);
    archive_entry_set_perm(entry.get(), 0600);
    archive_entry_set_size(entry.get(),
                           static_cast<la_int64_t>(file.size_bytes));
    Require(archive_write_header(writer.get(), entry.get()) == ARCHIVE_OK,
            "The batch entry could not be written.");
    std::ifstream input(file.source, std::ios::binary);
    std::uintmax_t written = 0;
    while (written < file.size_bytes) {
      if (check)
        check();
      input.read(buffer.data(),
                 static_cast<std::streamsize>(std::min<std::uintmax_t>(
                     buffer.size(), file.size_bytes - written)));
      const auto count = input.gcount();
      Require(count > 0 && archive_write_data(writer.get(), buffer.data(),
                                              count) == count,
              "A batch source file could not be read.");
      written += count;
    }
    Require(input.peek() == std::char_traits<char>::eof(),
            "A batch source file grew during packing.");
  }
  Require(archive_write_close(writer.get()) == ARCHIVE_OK,
          "The batch archive could not be closed.");
}

// Publish one checked member at a time. A cancelled extraction must not
// truncate a previous result or leave an incomplete file at its cache key.
class StagedMember {
public:
  explicit StagedMember(fs::path temporary)
      : temporary_(std::move(temporary)),
        output_(temporary_, std::ios::binary | std::ios::noreplace) {
    Require(output_.is_open(), "Cannot create a temporary batch member.");
    crypto_hash_sha256_init(&sha_);
  }

  ~StagedMember() {
    if (!temporary_.empty()) {
      if (output_.is_open()) output_.close();
      std::error_code ignored;
      fs::remove(temporary_, ignored);
    }
  }

  void Write(const char *data, std::streamsize size) {
    Require(bool(output_.write(data, size)), "Cannot save a batch member.");
    crypto_hash_sha256_update(&sha_,
                              reinterpret_cast<const unsigned char *>(data),
                              static_cast<unsigned long long>(size));
  }

  void Commit(const BatchFile &file, std::uintmax_t written) {
    output_.close();
    std::array<unsigned char, crypto_hash_sha256_BYTES> digest;
    crypto_hash_sha256_final(&sha_, digest.data());
    std::array<char, crypto_hash_sha256_BYTES * 2 + 1> hex;
    sodium_bin2hex(hex.data(), hex.size(), digest.data(), digest.size());
    Require(bool(output_) && written == file.size_bytes &&
                file.sha256 == hex.data(),
            "The received batch file failed its size or checksum check.");
    if (temporary_ != file.source)
      fs::rename(temporary_, file.source);
    temporary_.clear();
  }

private:
  fs::path temporary_;
  std::ofstream output_;
  crypto_hash_sha256_state sha_;
};

template <class Open>
void ReadArchive(const std::vector<BatchFile> &files,
                 const std::function<void()> &check, Open open,
                 bool private_staging = false) {
  (void)BatchManifest(files);
  std::unique_ptr<archive, decltype(&archive_read_free)> reader(
      archive_read_new(), archive_read_free);
  Require(bool(reader), "The batch archive reader could not be created.");
  archive_read_support_format_tar(reader.get());
  archive_read_support_filter_none(reader.get());
  Require(open(reader.get()) == ARCHIVE_OK,
          "The received batch could not be opened.");
  archive_entry *entry = nullptr;
  std::size_t i = 0;
  std::vector<char> buffer(1024 * 1024);
  // Each member is committed before the next one opens.
  const auto temporary_name =
      ".extract-" + naim::ComputeSha256Hex(naim::RandomTokenBase64(16));
  fs::path previous_parent;
  int status;
  while ((status = archive_read_next_header(reader.get(), &entry)) ==
         ARCHIVE_OK) {
    if (check)
      check();
    Require(
        i < files.size() && archive_entry_pathname(entry) &&
            std::string(archive_entry_pathname(entry)) == std::to_string(i) &&
            archive_entry_filetype(entry) == AE_IFREG &&
            !archive_entry_hardlink(entry) && !archive_entry_symlink(entry) &&
            archive_entry_size(entry) >= 0 &&
            static_cast<std::uintmax_t>(archive_entry_size(entry)) ==
                files[i].size_bytes,
        "The received batch contains an unexpected entry.");
    const auto &file = files[i++];
    const auto target_status = fs::symlink_status(file.source);
    Require(!fs::is_symlink(target_status),
            "The batch extraction target is a symbolic link.");
    const auto parent = file.source.parent_path();
    if (parent != previous_parent) {
      fs::create_directories(parent);
      previous_parent = parent;
    }
    // A private upload already has a staging path. Use exclusive creation
    // there on the first attempt. Retries and downloads replace only after
    // verification, so a failed extraction preserves earlier results.
    const bool direct = private_staging && !fs::exists(target_status);
    StagedMember output(direct ? file.source : parent / temporary_name);
    std::uintmax_t written = 0;
    for (;;) {
      if (check)
        check();
      const auto count =
          archive_read_data(reader.get(), buffer.data(), buffer.size());
      Require(count >= 0, "The batch payload could not be read.");
      if (!count)
        break;
      written += count;
      Require(written <= file.size_bytes,
              "The batch entry exceeded its declared size.");
      output.Write(buffer.data(), count);
    }
    output.Commit(file, written);
  }
  Require(status == ARCHIVE_EOF && i == files.size(),
          "The received batch is incomplete.");
}
} // namespace

void WriteBatchArchive(const std::vector<BatchFile> &files,
                       const fs::path &path,
                       const std::function<void()> &check) {
  WriteArchive(files, check, [&](archive *writer) {
    return archive_write_open_filename(writer, path.string().c_str());
  });
  Require(fs::file_size(path) <= max_archive,
          "The batch archive exceeded its size limit.");
}

static void ExtractArchive(const fs::path &path, const std::vector<BatchFile> &files,
                           const std::function<void()> &check, bool private_staging) {
  Require(!fs::is_symlink(path) && fs::file_size(path) <= max_archive,
          "The received batch is too large.");
  ReadArchive(files, check, [&](archive *reader) {
    return archive_read_open_filename(reader, path.string().c_str(), 1024 * 1024);
  }, private_staging);
}

void ReadBatchArchive(const fs::path &path, const std::vector<BatchFile> &files,
                      const std::function<void()> &check) {
  ExtractArchive(path, files, check, false);
}

std::string PackDownloadBatch(const std::vector<BatchFile> &files) {
  std::string body(DownloadCapacity(files), '\0');
  std::size_t used = 0;
  WriteArchive(files, {}, [&](archive *writer) {
    return archive_write_open_memory(writer, body.data(), body.size(), &used);
  });
  body.resize(used);
  return body;
}

void UnpackDownloadBatch(std::string_view body, const std::vector<BatchFile> &files,
                         const std::function<void()> &check) {
  (void)DownloadCapacity(files);
  Require(!body.empty() && body.size() <= kDownloadArchiveLimit,
          "Invalid download archive size.");
  ReadArchive(files, check, [&](archive *reader) {
    return archive_read_open_memory(reader, body.data(), body.size());
  });
}

FileBatchStore::FileBatchStore(fs::path root) : root_(fs::canonical(root)) {
  Require(root_ != root_.root_path(), "Configure a dedicated storage root.");
  fs::create_directories(Under(root_, ".naim-transfers/sessions"));
}
fs::path FileBatchStore::Session(const std::string &id) const {
  Require(Digest(id), "The batch identity is invalid.");
  return Under(root_, ".naim-transfers/sessions/" + id);
}
Json FileBatchStore::Prepare(const Json &manifest, const Json &sources) {
  ValidateBatchManifest(manifest);
  const auto id = naim::ComputeSha256Hex(manifest.dump());
  std::lock_guard lock(SessionLock(id));
  const auto session = Session(id);
  fs::create_directories(session);
  Index index(root_);
  index.Import(root_, sources);
  Json missing = Json::array();
  std::uintmax_t reused_bytes = 0;
  std::size_t reused = 0;
  for (std::size_t i = 0; i < manifest["files"].size(); ++i) {
    const auto &file = manifest["files"][i];
    const auto &relative =
        file.at("relative_path").get_ref<const std::string &>();
    const auto size = file.at("size_bytes").get<std::uintmax_t>();
    const auto &sha = file.at("sha256").get_ref<const std::string &>();
    fs::file_status status;
    const auto target = Under(root_, relative, &status);
    if (fs::exists(status)) {
      Require(Matches(target, status, size, sha),
              "The stored file conflicts with this content version.");
    } else {
      const auto hint = index.Find(file);
      if (hint.empty()) {
        missing.push_back(i);
        continue;
      }
      bool checked = false;
      fs::path candidate;
      bool reusable = false;
      try {
        candidate = Under(root_, hint);
        reusable = Matches(candidate, file);
      } catch (const std::runtime_error &) {
        reusable = false;
      }
      if (reusable) {
        fs::create_directories(target.parent_path());
        std::error_code error;
        fs::create_hard_link(candidate, target, error);
        if (error && error != std::errc::file_exists &&
            error != std::errc::cross_device_link)
          throw fs::filesystem_error("Cannot reuse a checked storage file",
                                     candidate, target, error);
        if (error == std::errc::cross_device_link)
          fs::copy_file(candidate, target, fs::copy_options::skip_existing);
        checked =
            !error; // The new hard link is the freshly checked source inode.
      } else
        index.Remove(file, hint);
      if (!checked) {
        status = fs::symlink_status(target);
        if (!fs::exists(status)) {
          missing.push_back(i);
          continue;
        }
        Require(Matches(target, status, size, sha),
                "A reused storage file changed.");
      }
    }
    index.Add(sha, size, relative);
    ++reused;
    reused_bytes += size;
  }
  const Json state{{"manifest", manifest},
                   {"missing", missing},
                   {"reused_files", reused},
                   {"reused_bytes", reused_bytes}};
  const auto state_path = session / "state.json";
  if (fs::exists(state_path) && Load(state_path) != state) {
    std::error_code ignored;
    fs::remove(session / "payload.tar", ignored);
    fs::remove(session / "receipt.json", ignored);
  }
  Save(state_path, state);
  const auto archive = session / "payload.tar";
  const auto offset = fs::exists(archive) ? fs::file_size(archive) : 0;
  Require(offset <= max_archive, "The partial batch is too large.");
  return {{"status", missing.empty() ? "already_exists" : "ready"},
          {"batch_id", id},
          {"missing", missing},
          {"next_offset", offset},
          {"reused_files", reused},
          {"reused_bytes", reused_bytes}};
}
Json FileBatchStore::Write(const std::string &id, std::uintmax_t offset,
                           const std::string &bytes) {
  std::lock_guard lock(SessionLock(id));
  const auto session = Session(id);
  // Prepare publishes the state atomically. Complete reads the full manifest.
  CheckStateFile(session / "state.json");
  const auto path = session / "payload.tar";
  const auto size = fs::exists(path) ? fs::file_size(path) : 0;
  Require(offset <= size && offset <= max_archive &&
              bytes.size() <= max_archive - offset &&
              bytes.size() <= 8 * 1024 * 1024,
          "The batch chunk offset or size is invalid.");
  if (offset < size) {
    Require(bytes.size() <= size - offset,
            "A repeated batch chunk overlaps new data.");
    std::ifstream in(path, std::ios::binary);
    in.seekg(offset);
    std::string previous(bytes.size(), '\0');
    in.read(previous.data(), previous.size());
    Require(previous == bytes, "A repeated batch chunk changed its bytes.");
    return {{"status", "chunk_written"}, {"next_offset", size}};
  }
  std::ofstream out(path, std::ios::binary | std::ios::app);
  out.write(bytes.data(), bytes.size());
  out.close();
  Require(bool(out), "The batch chunk could not be saved.");
  return {{"status", "chunk_written"}, {"next_offset", size + bytes.size()}};
}
Json FileBatchStore::Complete(const std::string &id) {
  std::lock_guard lock(SessionLock(id));
  const auto session = Session(id);
  const auto state = Load(session / "state.json");
  const auto &manifest = state.at("manifest");
  if (fs::exists(session / "receipt.json")) {
    for (const auto &file : manifest["files"])
      Require(Matches(Under(root_, file.at("relative_path")), file),
              "A completed batch file changed.");
    return Load(session / "receipt.json");
  }
  const auto unpacked = Under(session, "unpacked");
  std::vector<BatchFile> files;
  files.reserve(state.at("missing").size());
  for (const auto &index : state.at("missing")) {
    const auto &file = manifest["files"].at(index.get<std::size_t>());
    files.push_back({unpacked / std::to_string(files.size()),
                     file.at("relative_path"), file.at("sha256"),
                     file.at("size_bytes")});
  }
  if (!files.empty())
    ExtractArchive(session / "payload.tar", files, {}, true);
  Index index(root_);
  // Publish checked inodes before taking the SQLite writer lock. As on
  // rollback, retries verify any existing target before indexing it.
  fs::path previous_parent;
  for (const auto &file : files) {
    const auto target = Under(root_, file.relative_path);
    const auto parent = target.parent_path();
    if (parent != previous_parent) {
      fs::create_directories(parent);
      previous_parent = parent;
    }
    const auto error = PublishMember(file.source, target);
    Require(!error || error == std::errc::file_exists,
            "The checked batch file could not be committed.");
    if (error)
      Require(Matches(target, fs::symlink_status(target), file.size_bytes,
                      file.sha256),
              "The checked batch destination changed.");
  }
  index.Exec("BEGIN IMMEDIATE");
  try {
    for (const auto &file : files)
      index.Add(file.sha256, file.size_bytes, file.relative_path);
    index.Exec("COMMIT");
  } catch (...) {
    index.Exec("ROLLBACK");
    throw;
  }
  Json receipt{{"status", "completed"},
               {"batch_id", id},
               {"files_done", manifest["files"].size()},
               {"reused_files", state["reused_files"]},
               {"reused_bytes", state["reused_bytes"]}};
  Save(session / "receipt.json", receipt);
  std::error_code ignored;
  fs::remove(session / "payload.tar", ignored);
  fs::remove_all(session / "unpacked", ignored);
  return receipt;
}
void FileBatchStore::RememberSources(const std::vector<BatchFile> &files) {
  Index index(root_);
  index.Exec("BEGIN IMMEDIATE");
  try {
    for (const auto &file : files) {
      const auto relative = file.source.lexically_relative(root_);
      if (relative.empty() || relative == "." || relative.is_absolute() ||
          std::any_of(relative.begin(), relative.end(),
                      [](const auto &part) { return part == ".."; }))
        continue;
      const auto path = Under(root_, relative.generic_string());
      Require(Digest(file.sha256) &&
                  file.size_bytes <= static_cast<std::uintmax_t>(INT64_MAX) &&
                  fs::is_regular_file(path) &&
                  fs::file_size(path) == file.size_bytes,
              "The measured local source changed before indexing.");
      index.Add(file.sha256, file.size_bytes, relative.generic_string());
    }
    index.Exec("COMMIT");
  } catch (...) {
    index.Exec("ROLLBACK");
    throw;
  }
}
void FileBatchStore::Cancel(const std::string &id) {
  std::lock_guard lock(SessionLock(id));
  fs::remove_all(Session(id));
}
} // namespace naim::storage
