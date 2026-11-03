#include "naim/execution/workspace_files.h"
#include "naim/execution/detail/file_transfer_store.h"
#include "naim/execution/detail/path_codec.h"
#include "naim/execution/detail/task_file_descriptor.h"

#include <array>
#include <limits>
#include <mutex>
#include <openssl/evp.h>
#include <sqlite3.h>
#include <stdexcept>
#include <string_view>
#include <vector>
#if defined(_WIN32)
#include "naim/execution/detail/windows_support.h"
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace naim::execution {
namespace {
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
void check(int result, sqlite3 *database) {
  if (result != SQLITE_OK && result != SQLITE_DONE && result != SQLITE_ROW)
    throw std::runtime_error(std::string("File journal: ") +
                             sqlite3_errmsg(database));
}
void sql(sqlite3 *database, const char *text) {
  check(sqlite3_exec(database, text, nullptr, nullptr, nullptr), database);
}
class Statement final {
public:
  Statement(sqlite3 *database, const char *query) : database_(database) {
    sqlite3_stmt *value = nullptr;
    check(sqlite3_prepare_v2(database, query, -1, &value, nullptr), database);
    value_.reset(value);
  }
  void text(int index, const std::string &value) {
    check(sqlite3_bind_text64(value_.get(), index, value.data(), value.size(),
                              SQLITE_TRANSIENT, SQLITE_UTF8),
          database_);
  }
  void bytes(int index, const std::string &value) {
    check(sqlite3_bind_blob64(value_.get(), index, value.data(), value.size(),
                              SQLITE_TRANSIENT),
          database_);
  }
  void number(int index, sqlite3_int64 value) {
    check(sqlite3_bind_int64(value_.get(), index, value), database_);
  }
  bool row() {
    const auto result = sqlite3_step(value_.get());
    check(result, database_);
    return result == SQLITE_ROW;
  }
  std::string string(int index) const {
    const auto data = sqlite3_column_blob(value_.get(), index);
    const auto size = sqlite3_column_bytes(value_.get(), index);
    return size ? std::string(static_cast<const char *>(data), size)
                : std::string{};
  }
  sqlite3_int64 number(int index) const {
    return sqlite3_column_int64(value_.get(), index);
  }
  std::optional<unsigned> permissions(int index) const {
    if (sqlite3_column_type(value_.get(), index) == SQLITE_NULL)
      return {};
    const auto mode = number(index);
    if (mode < 0 || mode > 0777)
      throw std::runtime_error("Invalid file permissions in the save journal");
    return static_cast<unsigned>(mode);
  }
  void permissions(int index, std::optional<unsigned> mode) {
    if (mode)
      number(index, *mode);
    else
      check(sqlite3_bind_null(value_.get(), index), database_);
  }

private:
  sqlite3 *database_;
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> value_{
      nullptr, sqlite3_finalize};
};
class Lock final {
public:
  explicit Lock(sqlite3 *database) : database_(database) {
    sql(database_, "BEGIN IMMEDIATE");
  }
  ~Lock() { sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr); }

private:
  sqlite3 *database_;
};
std::string digest(std::initializer_list<std::string_view> fields) {
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
      EVP_MD_CTX_new(), EVP_MD_CTX_free);
  if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1)
    throw std::runtime_error("File version hash is unavailable");
  for (const auto field : fields) {
    const auto size = std::to_string(field.size()) + ":";
    if (EVP_DigestUpdate(context.get(), size.data(), size.size()) != 1 ||
        EVP_DigestUpdate(context.get(), field.data(), field.size()) != 1)
      throw std::runtime_error("File version hash is unavailable");
  }
  std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
  unsigned int size = 0;
  if (EVP_DigestFinal_ex(context.get(), bytes.data(), &size) != 1)
    throw std::runtime_error("File version hash is unavailable");
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  for (unsigned int i = 0; i < size; ++i) {
    result += hex[bytes[i] >> 4];
    result += hex[bytes[i] & 15];
  }
  return result;
}
std::string intent_fingerprint(const std::string &path,
                               const std::string &revision, bool exists,
                               std::uint64_t size, const std::string &sha,
                               std::optional<unsigned> permissions = {}) {
  if (permissions)
    return digest({path, revision, exists ? "present" : "absent",
                   std::to_string(size), sha, std::to_string(*permissions)});
  return digest({path, revision, exists ? "present" : "absent",
                 std::to_string(size), sha});
}
FileVersion version(const std::string &scope, const std::string &path,
                    std::string bytes, bool exists,
                    std::optional<unsigned> permissions = {}) {
  return {digest({scope, path}) + "." +
              digest({exists ? "present" : "absent", bytes,
                      permissions ? std::to_string(*permissions) : "unknown"}),
          std::move(bytes), exists, permissions};
}
std::string resource(const std::filesystem::path &path) {
  if (path.empty() || path.is_absolute() ||
      path.native().find(std::filesystem::path::value_type{}) !=
          std::filesystem::path::string_type::npos)
    throw std::runtime_error("Select a relative workspace file");
  for (const auto &part : path)
    if (part == "..")
      throw std::runtime_error("A workspace file cannot leave its root");
  const auto normalized = path.lexically_normal();
  if (normalized == ".")
    throw std::runtime_error("Select a workspace file, not a folder");
  return detail::path_bytes(normalized);
}
void operation_id(const std::string &id) {
  if (id.size() < 16 || id.size() > 128 ||
      id.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
          "0123456789-_") != std::string::npos)
    throw std::runtime_error("Invalid file operation ID");
}
Database open_database(const std::filesystem::path &directory,
                       const char *name) {
  const auto path = directory / name;
#if !defined(_WIN32)
  // Do not replace an existing lock inode when two owners start together.
  const auto descriptor = ::open(
      path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (descriptor >= 0)
    ::close(descriptor);
  else if (errno != EEXIST)
    throw std::runtime_error("The file journal could not be created");
#else
  auto parent = detail::windows::open_directory(directory);
  auto file = detail::windows::open_relative(
      parent.get(), detail::windows::wide(name),
      GENERIC_READ | GENERIC_WRITE | WRITE_DAC, false, true);
  if (detail::windows::information(file.get()).nNumberOfLinks != 1)
    throw std::runtime_error("The file journal cannot be a hard link");
  detail::windows::secure(file.get());
  file.reset();
#endif
  // Reject symbolic links and hard links before SQLite opens the private file.
  {
    TaskFile checked(directory, name, {});
  }
#if !defined(_WIN32)
  const auto permissions = std::filesystem::status(path).permissions();
  if ((permissions & (std::filesystem::perms::group_all |
                      std::filesystem::perms::others_all)) !=
      std::filesystem::perms::none)
    throw std::runtime_error("The file journal must be private");
#endif
  sqlite3 *raw = nullptr;
  const auto result =
      sqlite3_open_v2(detail::path_bytes(path).c_str(), &raw,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr);
  Database database(raw, sqlite3_close);
  check(result, database.get());
  check(sqlite3_busy_timeout(database.get(), 30000), database.get());
  sql(database.get(), "PRAGMA trusted_schema=OFF; PRAGMA synchronous=FULL");
  return database;
}
} // namespace

struct WorkspaceFiles::Impl {
  std::mutex mutex;
  std::filesystem::path root;
  TaskFilePolicy policy;
  WorkspaceFileLimits limits;
  std::string scope;
  Database lock_database{nullptr, sqlite3_close};
  Database database{nullptr, sqlite3_close};
  std::unique_ptr<detail::FileTransferStore> transfers;
  FileSaveReceipt save(const std::filesystem::path &relative,
                       const FileSaveRequest &request);
  FileSaveReceipt pending_transfer(const FileTransferInfo &info) {
    FileSaveReceipt result{
        info.id,
        info.closed ? FileSaveEffect::NotApplied : FileSaveEffect::Unknown,
        {},
        info.closed,
        info.closed ? "The staged save was closed before execution."
                    : "Upload is staged. No terminal save receipt is recorded.",
        digest({scope, info.path})};
    try {
      result.readback = read(info.path);
    } catch (const std::exception &error) {
      result.error += std::string(" Readback: ") + error.what();
    }
    return result;
  }
  std::optional<FileSaveReceipt> saved_upload(const FileTransferInfo &info) {
    auto row = lookup(info.id);
    if (!row.row())
      return std::nullopt;
    if (row.string(0) != info.path ||
        row.string(1) != intent_fingerprint(info.path, info.revision,
                                            info.exists, info.size, info.sha256,
                                            info.permissions))
      throw std::runtime_error(
          "Upload differs from the recorded save operation");
    return receipt(info.id, row);
  }
  FileSaveReceipt cancel_upload(const FileTransferInfo &info) {
    if (const auto saved = saved_upload(info)) {
      transfers->CloseUpload(info.id);
      return *saved;
    }
    (void)transfers->CheckUpload(info.path,
                                 {info.id, info.revision, info.sha256,
                                  info.size, info.exists, info.permissions});
    Statement tombstone(
        database.get(),
        "INSERT INTO saves VALUES(?,?,?,?,'',X'',0,X'',?,?,?,1)");
    tombstone.text(1, scope);
    tombstone.text(2, info.id);
    tombstone.text(3, info.path);
    tombstone.text(4, intent_fingerprint(info.path, info.revision, info.exists,
                                         info.size, info.sha256,
                                         info.permissions));
    tombstone.number(5, info.exists);
    tombstone.number(6, static_cast<int>(FileSaveEffect::NotApplied));
    tombstone.text(7, "No save was started. This operation ID is now closed.");
    tombstone.row();
    transfers->CloseUpload(info.id);
    auto closed = lookup(info.id);
    if (!closed.row())
      throw std::runtime_error("Stopped upload receipt is unavailable");
    return receipt(info.id, closed);
  }

  FileVersion read(const std::string &path) {
    const auto native = detail::path_from_bytes(path);
    if (!TaskFile::exists(root, native, policy))
      return version(scope, path, {}, false);
    const TaskFile file(root, native, policy);
    const auto permissions = file.mode();
    auto bytes = file.read_bytes(limits.file_bytes);
    if (file.mode() != permissions)
      throw std::runtime_error("The file permissions changed during the read");
    return version(scope, path, std::move(bytes), true, permissions);
  }
  Statement lookup(const std::string &id) {
    Statement row(database.get(),
                  "SELECT saves.path,fingerprint,before_revision,before_bytes,"
                  "before_exists,new_bytes,new_exists,effect,error,finished,"
                  "before_mode,new_mode FROM saves LEFT JOIN save_permissions "
                  "USING(scope,operation_id) WHERE scope=? AND operation_id=?");
    row.text(1, scope);
    row.text(2, id);
    return row;
  }
  FileSaveReceipt receipt(const std::string &id, Statement &row) {
    FileSaveReceipt result;
    result.operation_id = id;
    result.resource_id = digest({scope, row.string(0)});
    result.effect = static_cast<FileSaveEffect>(row.number(7));
    result.error = row.string(8);
    if (result.effect == FileSaveEffect::Applied) {
      // This is the recorded commit version. Read() obtains the current file.
      result.readback = version(scope, row.string(0), row.string(5),
                                row.number(6) != 0, row.permissions(11));
    } else {
      try {
        result.readback = read(row.string(0));
      } catch (const std::exception &error) {
        result.error += std::string(" Readback: ") + error.what();
      }
    }
    if (!row.number(9)) {
      // The process lock excludes an active writer. A prepared record means
      // the previous owner stopped before it committed a terminal receipt.
      result.error = "The file owner stopped before it recorded the result. "
                     "Inspect the current file before another write.";
      finish(id, FileSaveEffect::Unknown, result.error);
    }
    return result;
  }
  void finish(const std::string &id, FileSaveEffect effect,
              const std::string &error) {
    Statement update(database.get(),
                     "UPDATE saves SET effect=?,error=?,finished=1 "
                     "WHERE scope=? AND operation_id=?");
    update.number(1, static_cast<int>(effect));
    update.text(2, error);
    update.text(3, scope);
    update.text(4, id);
    update.row();
    transfers->CloseUpload(id);
  }
};

WorkspaceFiles::WorkspaceFiles(std::filesystem::path root,
                               std::filesystem::path private_state,
                               std::string principal, TaskFilePolicy policy,
                               WorkspaceFileLimits limits)
    : impl_(std::make_unique<Impl>()) {
  if (principal.empty() || private_state.empty() ||
      !std::filesystem::is_directory(root) || limits.file_bytes == 0 ||
      limits.file_bytes > 64ULL * 1024 * 1024 || limits.transfer_bytes == 0 ||
      !limits.transfer_records || !limits.transfer_chunk_bytes ||
      limits.transfer_chunk_bytes > 256 * 1024 ||
      limits.transfer_bytes > static_cast<std::uintmax_t>(
                                  std::numeric_limits<sqlite3_int64>::max()) ||
      limits.checkpoint_bytes > static_cast<std::uintmax_t>(
                                    std::numeric_limits<sqlite3_int64>::max()))
    throw std::runtime_error("Invalid workspace file owner configuration");
  impl_->root = std::filesystem::canonical(root);
  if (std::filesystem::is_symlink(
          std::filesystem::symlink_status(private_state)))
    throw std::runtime_error("The file journal cannot be a symbolic link");
  private_state = std::filesystem::weakly_canonical(private_state);
  const auto relative = private_state.lexically_relative(impl_->root);
  if (private_state == impl_->root ||
      (!relative.empty() && !relative.is_absolute() &&
       *relative.begin() != ".."))
    throw std::runtime_error("The file journal must be outside the workspace");
  std::vector<std::filesystem::path> created_directories;
  for (auto missing = private_state; !std::filesystem::exists(missing);
       missing = missing.parent_path())
    created_directories.push_back(missing);
#if defined(_WIN32)
  detail::windows::private_directory(private_state);
#else
  std::filesystem::create_directories(private_state);
  for (const auto &created : created_directories)
    std::filesystem::permissions(created, std::filesystem::perms::owner_all);
#endif
#if !defined(_WIN32)
  if (!created_directories.empty()) {
    created_directories.push_back(created_directories.back().parent_path());
    for (const auto &created : created_directories) {
      detail::TaskFileDescriptor directory(::open(
          created.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
      if (directory.value < 0 || ::fsync(directory.value) != 0)
        throw std::runtime_error(
            "The file journal folder could not be committed");
    }
  }
#endif
#if !defined(_WIN32)
  const auto permissions = std::filesystem::status(private_state).permissions();
  if ((permissions & (std::filesystem::perms::group_all |
                      std::filesystem::perms::others_all)) !=
      std::filesystem::perms::none)
    throw std::runtime_error("The file journal folder must be private");
#endif
  policy.protected_paths.push_back(private_state);
  impl_->policy = std::move(policy);
  impl_->limits = limits;
  impl_->scope = digest({detail::path_bytes(impl_->root), principal});
  impl_->lock_database = open_database(private_state, "owner-lock.sqlite");
  {
    Lock lock(impl_->lock_database.get());
    impl_->database = open_database(private_state, "files.sqlite");
    sql(impl_->database.get(),
        "CREATE TABLE IF NOT EXISTS saves("
        "scope TEXT NOT NULL,operation_id TEXT NOT NULL,path TEXT NOT NULL,"
        "fingerprint TEXT NOT NULL,before_revision TEXT NOT NULL,"
        "before_bytes BLOB NOT NULL,before_exists INTEGER NOT NULL,"
        "new_bytes BLOB NOT NULL,new_exists INTEGER NOT NULL,"
        "effect INTEGER NOT NULL,error TEXT NOT NULL,finished INTEGER NOT NULL,"
        "PRIMARY KEY(scope,operation_id)) WITHOUT ROWID");
    sql(impl_->database.get(),
        "CREATE TABLE IF NOT EXISTS save_permissions("
        "scope TEXT NOT NULL,operation_id TEXT NOT NULL,"
        "before_mode INTEGER,new_mode INTEGER,"
        "PRIMARY KEY(scope,operation_id)) WITHOUT ROWID");
    impl_->transfers = std::make_unique<detail::FileTransferStore>(
        impl_->database.get(), impl_->scope, limits);
  }
}
WorkspaceFiles::~WorkspaceFiles() = default;
Json WorkspaceFiles::StoragePolicy() {
  std::lock_guard guard(impl_->mutex);
  Lock lock(impl_->lock_database.get());
  Statement used(
      impl_->database.get(),
      "SELECT COALESCE(SUM(length(before_bytes)+length(new_bytes)),0) FROM "
      "saves");
  used.row();
  return {{"fileBytes", impl_->limits.file_bytes},
          {"checkpointBytes", impl_->limits.checkpoint_bytes},
          {"checkpointUsedBytes", used.number(0)},
          {"checkpointAccounting", "retained_before_and_after_payloads"},
          {"capacityScope", "owner_journal"},
          {"transferBytes", impl_->limits.transfer_bytes},
          {"activeTransferLimit", impl_->limits.transfer_records},
          {"chunkBytes", impl_->limits.transfer_chunk_bytes}};
}
Json WorkspaceFiles::Checkpoints(const std::filesystem::path &relative,
                                 const std::string &cursor, std::size_t count) {
  if (!count || count > 200)
    throw std::invalid_argument("Select a checkpoint page of 1 to 200 entries");
  const auto path = resource(relative);
  const auto source = digest({impl_->scope, path});
  std::string after;
  if (!cursor.empty()) {
    if (!cursor.starts_with(source + ":"))
      throw std::invalid_argument(
          "The checkpoint cursor belongs to another file owner");
    after = cursor.substr(source.size() + 1);
    operation_id(after);
  }
  std::lock_guard guard(impl_->mutex);
  Lock lock(impl_->lock_database.get());
  Statement rows(
      impl_->database.get(),
      "SELECT "
      "saves.operation_id,before_revision,length(before_bytes),before_exists,"
      "before_mode,effect,finished FROM saves LEFT JOIN save_permissions "
      "USING(scope,operation_id) "
      "WHERE scope=? AND saves.path=? AND saves.operation_id>? AND "
      "before_revision<>'' "
      "ORDER BY saves.operation_id LIMIT ?");
  rows.text(1, impl_->scope);
  rows.text(2, path);
  rows.text(3, after);
  rows.number(4, static_cast<sqlite3_int64>(count + 1));
  Json items = Json::array();
  bool more = false;
  while (rows.row()) {
    if (items.size() == count) {
      more = true;
      break;
    }
    const auto mode = rows.permissions(4);
    const bool finished = rows.number(6) != 0;
    const auto effect = static_cast<FileSaveEffect>(rows.number(5));
    items.push_back(
        {{"operationId", rows.string(0)},
         {"revision", rows.string(1)},
         {"size", rows.number(2)},
         {"exists", rows.number(3) != 0},
         {"permissions", mode ? Json(*mode) : Json(nullptr)},
         {"effect", !finished || effect == FileSaveEffect::Unknown ? "unknown"
                    : effect == FileSaveEffect::Applied            ? "applied"
                                                        : "not_applied"},
         {"executionFinished", finished}});
  }
  return {{"path", path},
          {"resourceId", source},
          {"items", items},
          {"view", "live"},
          {"order", "operation_id"},
          {"hasMore", more},
          {"nextCursor",
           more ? Json(source + ":" +
                       items.back().at("operationId").get<std::string>())
                : Json(nullptr)}};
}
FileVersion WorkspaceFiles::Read(const std::filesystem::path &relative) {
  std::lock_guard guard(impl_->mutex);
  Lock lock(impl_->lock_database.get());
  return impl_->read(resource(relative));
}
FileSaveReceipt
WorkspaceFiles::Impl::save(const std::filesystem::path &relative,
                           const FileSaveRequest &request) {
  operation_id(request.operation_id);
  const auto path = resource(relative);
  if (request.expected_revision.empty() ||
      request.bytes.size() > limits.file_bytes ||
      (!request.exists && (!request.bytes.empty() || request.permissions)) ||
      (request.permissions && *request.permissions > 0777))
    throw std::runtime_error("Invalid file save request or file size limit");
  const auto fingerprint = intent_fingerprint(
      path, request.expected_revision, request.exists, request.bytes.size(),
      detail::file_content_sha256(request.bytes), request.permissions);
  {
    auto previous = lookup(request.operation_id);
    if (previous.row()) {
      if (previous.string(1) != fingerprint)
        throw std::runtime_error("A file operation ID cannot be reused");
      return receipt(request.operation_id, previous);
    }
  }
  if (!transfers->AdmitSave(path, request))
    return pending_transfer(*transfers->Find(request.operation_id));
  const auto before = read(path);
  const auto new_mode =
      request.exists
          ? request.permissions.value_or(before.permissions.value_or(0600))
          : 0;
  FileSaveReceipt result{
      request.operation_id, FileSaveEffect::NotApplied, before, true, {},
      digest({scope, path})};
  {
    Statement used(
        database.get(),
        "SELECT COALESCE(SUM(length(before_bytes)+length(new_bytes)),0) "
        "FROM saves");
    used.row();
    const auto charge = before.bytes.size() + request.bytes.size();
    const auto total = static_cast<std::uintmax_t>(used.number(0));
    if (total > limits.checkpoint_bytes ||
        charge > limits.checkpoint_bytes - total)
      throw std::runtime_error(
          "The file checkpoint store is full. No file was changed.");
    Statement modes(database.get(),
                    "INSERT OR REPLACE INTO save_permissions VALUES(?,?,?,?)");
    modes.text(1, scope);
    modes.text(2, request.operation_id);
    modes.permissions(3, before.permissions);
    modes.permissions(4, request.exists ? std::optional<unsigned>(new_mode)
                                        : std::nullopt);
    modes.row();
    Statement intent(database.get(),
                     "INSERT INTO saves VALUES(?,?,?,?,?,?,?,?,?,?,?,0)");
    intent.text(1, scope);
    intent.text(2, request.operation_id);
    intent.text(3, path);
    intent.text(4, fingerprint);
    intent.text(5, before.revision);
    intent.bytes(6, before.bytes);
    intent.number(7, before.exists);
    intent.bytes(8, request.bytes);
    intent.number(9, request.exists);
    intent.number(10, static_cast<int>(FileSaveEffect::Unknown));
    intent.text(11, "");
    intent.row(); // An autocommit record precedes every possible file effect.
  }
  if (before.revision != request.expected_revision) {
    result.error =
        "The file changed. Review the current version before saving.";
    finish(request.operation_id, result.effect, result.error);
    return result;
  }
  bool invoked = false;
  try {
    result.readback = read(path);
    if (result.readback->revision != before.revision) {
      result.error = "The file changed while the save was prepared.";
    } else {
      invoked = true;
      if (request.exists)
        TaskFile::write(root, detail::path_from_bytes(path), request.bytes,
                        policy, new_mode);
      else if (before.exists)
        TaskFile::remove(root, detail::path_from_bytes(path), policy);
      result.readback = read(path);
      if (result.readback->exists == request.exists &&
          result.readback->bytes == request.bytes &&
          (!request.exists || result.readback->permissions == new_mode))
        result.effect = FileSaveEffect::Applied;
      else {
        result.effect = FileSaveEffect::Unknown;
        result.error =
            "The file after the save differs from the requested bytes.";
      }
    }
  } catch (const std::exception &error) {
    result.effect =
        invoked ? FileSaveEffect::Unknown : FileSaveEffect::NotApplied;
    result.error = error.what();
    result.readback.reset();
    try {
      result.readback = read(path);
    } catch (const std::exception &) {
    }
  }
  finish(request.operation_id, result.effect, result.error);
  return result;
}
FileSaveReceipt WorkspaceFiles::Save(const std::filesystem::path &relative,
                                     const FileSaveRequest &request) {
  std::lock_guard guard(impl_->mutex);
  Lock lock(impl_->lock_database.get());
  return impl_->save(relative, request);
}
FileSaveReceipt WorkspaceFiles::Receipt(const std::string &id) {
  std::lock_guard guard(impl_->mutex);
  operation_id(id);
  Lock lock(impl_->lock_database.get());
  auto row = impl_->lookup(id);
  if (row.row())
    return impl_->receipt(id, row);
  const auto transfer = impl_->transfers->Find(id);
  if (transfer && transfer->upload)
    return impl_->pending_transfer(*transfer);
  throw std::runtime_error(
      "File operation not found for this owner and workspace");
}
FileSaveReceipt WorkspaceFiles::Abandon(const std::filesystem::path &relative,
                                        const FileSaveRequest &request) {
  std::lock_guard guard(impl_->mutex);
  operation_id(request.operation_id);
  const auto path = resource(relative);
  if (!request.expected_revision.starts_with(digest({impl_->scope, path}) +
                                             "."))
    throw std::runtime_error(
        "The pending save belongs to another workspace or file");
  if (request.expected_revision.empty() ||
      request.bytes.size() > impl_->limits.file_bytes ||
      (!request.exists && (!request.bytes.empty() || request.permissions)) ||
      (request.permissions && *request.permissions > 0777))
    throw std::runtime_error("Invalid file save request or file size limit");
  Lock lock(impl_->lock_database.get());
  const auto fingerprint = intent_fingerprint(
      path, request.expected_revision, request.exists, request.bytes.size(),
      detail::file_content_sha256(request.bytes), request.permissions);
  auto previous = impl_->lookup(request.operation_id);
  if (previous.row()) {
    if (previous.string(1) != fingerprint)
      throw std::runtime_error("A file operation ID cannot be reused");
    return impl_->receipt(request.operation_id, previous);
  }
  (void)impl_->transfers->AdmitSave(path, request);
  Statement tombstone(impl_->database.get(),
                      "INSERT INTO saves VALUES(?,?,?,?,'',X'',0,X'',?,?,?,1)");
  tombstone.text(1, impl_->scope);
  tombstone.text(2, request.operation_id);
  tombstone.text(3, path);
  tombstone.text(4, fingerprint);
  tombstone.number(5, request.exists);
  tombstone.number(6, static_cast<int>(FileSaveEffect::NotApplied));
  tombstone.text(7, "No save was started. This operation ID is now closed.");
  tombstone.row();
  impl_->transfers->CloseUpload(request.operation_id);
  auto closed = impl_->lookup(request.operation_id);
  if (!closed.row())
    throw std::runtime_error("The stopped save receipt is unavailable");
  return impl_->receipt(request.operation_id, closed);
}
FileVersion WorkspaceFiles::Checkpoint(const std::string &id) {
  std::lock_guard guard(impl_->mutex);
  operation_id(id);
  Lock lock(impl_->lock_database.get());
  auto row = impl_->lookup(id);
  if (!row.row() || row.string(2).empty())
    throw std::runtime_error(
        "File checkpoint not found for this owner and workspace");
  return {row.string(2), row.string(3), row.number(4) != 0,
          row.permissions(10)};
}
FileTransferInfo WorkspaceFiles::BeginDownload(const std::string &id,
                                               FileTransferSource source,
                                               const std::string &target) {
  std::lock_guard guard(impl_->mutex);
  operation_id(id);
  if (source != FileTransferSource::Current &&
      source != FileTransferSource::Checkpoint &&
      source != FileTransferSource::Receipt)
    throw std::runtime_error("Invalid file snapshot source");
  const auto selected = source == FileTransferSource::Current
                            ? resource(detail::path_from_bytes(target))
                            : target;
  if (source != FileTransferSource::Current)
    operation_id(selected);
  const auto origin =
      std::string(source == FileTransferSource::Current      ? "current:"
                  : source == FileTransferSource::Checkpoint ? "checkpoint:"
                                                             : "receipt:") +
      selected;
  Lock lock(impl_->lock_database.get());
  if (const auto retained = impl_->transfers->Find(id)) {
    if (retained->upload || retained->source_id != origin)
      throw std::runtime_error("A download ID cannot name another source");
    return *retained; // Resume the original snapshot, not a fresh file read.
  }
  std::string path;
  FileVersion observed;
  if (source == FileTransferSource::Current) {
    path = selected;
    observed = impl_->read(path);
  } else {
    auto row = impl_->lookup(selected);
    if (source == FileTransferSource::Checkpoint) {
      if (!row.row() || row.string(2).empty())
        throw std::runtime_error(
            "File checkpoint was not found for this owner");
      path = row.string(0);
      observed = {row.string(2), row.string(3), row.number(4) != 0,
                  row.permissions(10)};
    } else {
      FileSaveReceipt receipt;
      if (row.row()) {
        path = row.string(0);
        receipt = impl_->receipt(selected, row);
      } else {
        const auto staged = impl_->transfers->Find(selected);
        if (!staged || !staged->upload)
          throw std::runtime_error("Save receipt was not found for this owner");
        path = staged->path;
        receipt = impl_->pending_transfer(*staged);
      }
      if (!receipt.readback)
        throw std::runtime_error("The save has no available readback version");
      observed = std::move(*receipt.readback);
    }
  }
  return impl_->transfers->StageRead(id, path, observed, origin);
}
FileTransferPart WorkspaceFiles::Download(const std::string &id,
                                          std::uint64_t offset,
                                          std::size_t count) {
  std::lock_guard guard(impl_->mutex);
  operation_id(id);
  Lock lock(impl_->lock_database.get());
  const auto info = impl_->transfers->Find(id);
  if (!info || info->upload)
    throw std::runtime_error("This is not an observed file snapshot");
  return impl_->transfers->Read(id, offset, count);
}
void WorkspaceFiles::ReleaseDownload(const std::string &id) {
  std::lock_guard guard(impl_->mutex);
  operation_id(id);
  Lock lock(impl_->lock_database.get());
  const auto info = impl_->transfers->Find(id);
  if (!info || info->upload)
    throw std::runtime_error("This is not an observed file snapshot");
  impl_->transfers->Close(id);
}
FileTransferInfo
WorkspaceFiles::BeginUpload(const std::filesystem::path &relative,
                            const FileUploadRequest &request) {
  std::lock_guard guard(impl_->mutex);
  operation_id(request.operation_id);
  const auto path = resource(relative);
  if (!request.expected_revision.starts_with(digest({impl_->scope, path}) +
                                             "."))
    throw std::runtime_error("The upload belongs to another workspace or file");
  Lock lock(impl_->lock_database.get());
  const FileTransferInfo proposed{request.operation_id,
                                  path,
                                  request.expected_revision,
                                  request.sha256,
                                  {},
                                  request.size,
                                  0,
                                  request.exists,
                                  true,
                                  false,
                                  request.permissions};
  impl_->transfers->ValidateUpload(request);
  if (impl_->saved_upload(proposed)) {
    auto finished = proposed;
    finished.closed = true;
    return finished;
  }
  return impl_->transfers->StageWrite(path, request);
}
FileTransferInfo WorkspaceFiles::Upload(const std::string &id,
                                        std::uint64_t offset,
                                        std::string_view bytes) {
  std::lock_guard guard(impl_->mutex);
  operation_id(id);
  Lock lock(impl_->lock_database.get());
  return impl_->transfers->Append(id, offset, bytes);
}
FileSaveReceipt WorkspaceFiles::CommitUpload(const std::string &id) {
  std::lock_guard guard(impl_->mutex);
  operation_id(id);
  Lock lock(impl_->lock_database.get());
  auto recorded = impl_->lookup(id);
  if (recorded.row())
    return impl_->receipt(id, recorded);
  const auto info = impl_->transfers->Find(id);
  if (!info || !info->upload)
    throw std::runtime_error("Upload was not found for this owner");
  if (info->closed)
    return impl_->pending_transfer(*info);
  const auto request = impl_->transfers->Ready(id);
  return impl_->save(detail::path_from_bytes(info->path), request);
}
FileSaveReceipt WorkspaceFiles::AbortUpload(const std::string &id) {
  std::lock_guard guard(impl_->mutex);
  operation_id(id);
  Lock lock(impl_->lock_database.get());
  auto row = impl_->lookup(id);
  if (row.row()) {
    auto result = impl_->receipt(id, row);
    impl_->transfers->CloseUpload(id);
    return result;
  }
  const auto info = impl_->transfers->Find(id);
  if (!info || !info->upload)
    throw std::runtime_error("Upload was not found for this owner");
  return impl_->cancel_upload(*info);
}
FileSaveReceipt
WorkspaceFiles::AbortUpload(const std::filesystem::path &relative,
                            const FileUploadRequest &request) {
  std::lock_guard guard(impl_->mutex);
  operation_id(request.operation_id);
  const auto path = resource(relative);
  if (!request.expected_revision.starts_with(digest({impl_->scope, path}) +
                                             "."))
    throw std::runtime_error(
        "The stopped upload belongs to another workspace or file");
  Lock lock(impl_->lock_database.get());
  const FileTransferInfo proposed{request.operation_id,
                                  path,
                                  request.expected_revision,
                                  request.sha256,
                                  {},
                                  request.size,
                                  0,
                                  request.exists,
                                  true,
                                  false,
                                  request.permissions};
  impl_->transfers->ValidateUpload(request);
  return impl_->cancel_upload(proposed);
}
const WorkspaceFileLimits &WorkspaceFiles::Limits() const {
  return impl_->limits;
}
} // namespace naim::execution
