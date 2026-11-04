#include "naim/execution/detail/file_transfer_store.h"

#include <algorithm>
#include <array>
#include <limits>
#include <openssl/evp.h>
#include <stdexcept>

namespace naim::execution::detail {
namespace {
void check(int code, sqlite3 *database) {
  if (code != SQLITE_OK && code != SQLITE_ROW && code != SQLITE_DONE)
    throw std::runtime_error(std::string("File transfer journal: ") +
                             sqlite3_errmsg(database));
}
void sql(sqlite3 *database, const char *text) {
  check(sqlite3_exec(database, text, nullptr, nullptr, nullptr), database);
}
class Query final {
public:
  Query(sqlite3 *database, const char *sql) : database_(database) {
    sqlite3_stmt *raw = nullptr;
    check(sqlite3_prepare_v2(database, sql, -1, &raw, nullptr), database);
    statement_.reset(raw);
  }
  void text(int index, std::string_view value) {
    check(sqlite3_bind_text64(statement_.get(), index, value.data(),
                              value.size(), SQLITE_TRANSIENT, SQLITE_UTF8),
          database_);
  }
  void bytes(int index, std::string_view value) {
    // SQLite treats a null pointer as SQL NULL, even for an empty blob.
    const auto *data = value.empty() ? "" : value.data();
    check(sqlite3_bind_blob64(statement_.get(), index, data, value.size(),
                              SQLITE_TRANSIENT),
          database_);
  }
  void number(int index, sqlite3_int64 value) {
    check(sqlite3_bind_int64(statement_.get(), index, value), database_);
  }
  bool row() {
    const auto result = sqlite3_step(statement_.get());
    check(result, database_);
    return result == SQLITE_ROW;
  }
  std::string string(int index) const {
    const auto size = sqlite3_column_bytes(statement_.get(), index);
    return size ? std::string(static_cast<const char *>(
                                  sqlite3_column_blob(statement_.get(), index)),
                              size)
                : std::string{};
  }
  sqlite3_int64 number(int index) const {
    return sqlite3_column_int64(statement_.get(), index);
  }
  std::optional<unsigned> permissions(int index) const {
    if (sqlite3_column_type(statement_.get(), index) == SQLITE_NULL)
      return {};
    const auto mode = number(index);
    if (mode < 0 || mode > 0777)
      throw std::runtime_error("Invalid saved transfer permissions");
    return static_cast<unsigned>(mode);
  }
  void permissions(int index, std::optional<unsigned> mode) {
    if (mode)
      number(index, *mode);
    else
      check(sqlite3_bind_null(statement_.get(), index), database_);
  }

private:
  sqlite3 *database_;
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement_{
      nullptr, sqlite3_finalize};
};
class Transaction final {
public:
  explicit Transaction(sqlite3 *database) : database_(database) {
    sql(database_, "BEGIN IMMEDIATE");
  }
  ~Transaction() {
    if (!finished_)
      sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
  }
  void commit() {
    sql(database_, "COMMIT");
    finished_ = true;
  }

private:
  sqlite3 *database_;
  bool finished_ = false;
};
void hash_shape(const std::string &value) {
  if (value.size() != 64 ||
      value.find_first_not_of("0123456789abcdef") != std::string::npos)
    throw std::runtime_error("A file transfer requires a complete SHA-256");
}
} // namespace

std::string file_content_sha256(std::string_view bytes) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> output{};
  unsigned size = 0;
  if (EVP_Digest(bytes.data(), bytes.size(), output.data(), &size, EVP_sha256(),
                 nullptr) != 1)
    throw std::runtime_error("File content hash is unavailable");
  constexpr char hex[] = "0123456789abcdef";
  std::string value;
  for (unsigned index = 0; index < size; ++index) {
    value += hex[output[index] >> 4];
    value += hex[output[index] & 15];
  }
  return value;
}
FileTransferStore::FileTransferStore(sqlite3 *database, std::string scope,
                                     WorkspaceFileLimits limits)
    : database_(database), scope_(std::move(scope)), limits_(limits) {
  sql(database_, "CREATE TABLE IF NOT EXISTS file_transfers("
                 "scope TEXT NOT NULL,id TEXT NOT NULL,path TEXT NOT "
                 "NULL,revision TEXT NOT NULL,"
                 "sha256 TEXT NOT NULL,source_id TEXT NOT NULL,size INTEGER "
                 "NOT NULL,received INTEGER NOT NULL,"
                 "exists_flag INTEGER NOT NULL,upload INTEGER NOT NULL,closed "
                 "INTEGER NOT NULL,"
                 "bytes BLOB NOT NULL,UNIQUE(scope,id))");
  bool permissions_column = false;
  {
    Query columns(database_, "PRAGMA table_info(file_transfers)");
    while (columns.row())
      permissions_column |= columns.string(1) == "permissions";
  }
  if (!permissions_column)
    sql(database_, "ALTER TABLE file_transfers ADD COLUMN permissions INTEGER");
}
std::optional<FileTransferInfo> FileTransferStore::Find(const std::string &id) {
  Query row(database_, "SELECT "
                       "path,revision,sha256,source_id,size,received,exists_"
                       "flag,upload,closed,permissions "
                       "FROM file_transfers WHERE scope=? AND id=?");
  row.text(1, scope_);
  row.text(2, id);
  if (!row.row())
    return std::nullopt;
  if (row.number(4) < 0 || std::uint64_t(row.number(4)) > limits_.file_bytes ||
      row.number(5) < 0 || row.number(5) > row.number(4))
    throw std::runtime_error("Invalid saved file transfer size");
  return FileTransferInfo{id,
                          row.string(0),
                          row.string(1),
                          row.string(2),
                          row.string(3),
                          static_cast<std::uint64_t>(row.number(4)),
                          static_cast<std::uint64_t>(row.number(5)),
                          row.number(6) != 0,
                          row.number(7) != 0,
                          row.number(8) != 0,
                          row.permissions(9)};
}
void FileTransferStore::Capacity(std::uint64_t charge) {
  Query used(
      database_,
      "SELECT COUNT(*),COALESCE(SUM(length(bytes)),0) FROM file_transfers");
  used.row();
  const auto total = static_cast<std::uint64_t>(used.number(1));
  if (used.number(0) < 0 ||
      static_cast<std::uint64_t>(used.number(0)) >= limits_.transfer_records ||
      total > limits_.transfer_bytes || charge > limits_.transfer_bytes - total)
    throw std::runtime_error("The private file transfer store is full. No "
                             "project file was changed.");
}
FileTransferInfo FileTransferStore::StageRead(const std::string &id,
                                              const std::string &path,
                                              const FileVersion &source,
                                              const std::string &source_id) {
  const auto sha = file_content_sha256(source.bytes);
  if (const auto old = Find(id)) {
    if (old->upload || old->path != path || old->revision != source.revision ||
        old->sha256 != sha || old->exists != source.exists ||
        old->size != source.bytes.size() || old->source_id != source_id ||
        old->permissions != source.permissions)
      throw std::runtime_error(
          "A transfer ID cannot name another file snapshot");
    return *old;
  }
  if (source.bytes.size() > limits_.file_bytes)
    throw std::runtime_error("File snapshot exceeds the owner size policy");
  Capacity(source.bytes.size());
  Query insert(database_,
               "INSERT INTO file_transfers VALUES(?,?,?,?,?,?,?,?,?,0,0,?,?)");
  insert.text(1, scope_);
  insert.text(2, id);
  insert.text(3, path);
  insert.text(4, source.revision);
  insert.text(5, sha);
  insert.text(6, source_id);
  insert.number(7, source.bytes.size());
  insert.number(8, source.bytes.size());
  insert.number(9, source.exists);
  insert.bytes(10, source.bytes);
  insert.permissions(11, source.permissions);
  insert.row();
  return *Find(id);
}
void FileTransferStore::ValidateUpload(const FileUploadRequest &request) {
  hash_shape(request.sha256);
  if (request.size > limits_.file_bytes ||
      (!request.exists && (request.size != 0 || request.permissions)) ||
      (request.permissions && *request.permissions > 0777) ||
      (request.size == 0 && request.sha256 != file_content_sha256({})))
    throw std::runtime_error(
        "Invalid upload size, existence or empty-file hash");
}
std::optional<FileTransferInfo>
FileTransferStore::CheckUpload(const std::string &path,
                               const FileUploadRequest &request) {
  ValidateUpload(request);
  const auto old = Find(request.operation_id);
  if (old && (!old->upload || old->path != path ||
              old->revision != request.expected_revision ||
              old->sha256 != request.sha256 || old->size != request.size ||
              old->exists != request.exists ||
              old->permissions != request.permissions))
    throw std::runtime_error(
        "A file upload ID cannot be reused with another intent");
  return old;
}
FileTransferInfo
FileTransferStore::StageWrite(const std::string &path,
                              const FileUploadRequest &request) {
  if (const auto old = CheckUpload(path, request))
    return *old;
  Capacity(request.size);
  Query insert(database_, "INSERT INTO file_transfers "
                          "VALUES(?,?,?,?,?,'',?,?,?,1,0,zeroblob(?),?)");
  insert.text(1, scope_);
  insert.text(2, request.operation_id);
  insert.text(3, path);
  insert.text(4, request.expected_revision);
  insert.text(5, request.sha256);
  insert.number(6, request.size);
  insert.number(7, 0);
  insert.number(8, request.exists);
  insert.number(9, request.size);
  insert.permissions(10, request.permissions);
  insert.row();
  return *Find(request.operation_id);
}
FileTransferPart FileTransferStore::Read(const std::string &id,
                                         std::uint64_t offset,
                                         std::size_t count) {
  const auto info = Find(id);
  if (!info || info->closed)
    throw std::runtime_error("File transfer is unavailable or closed");
  if (count > limits_.transfer_chunk_bytes || offset > info->received)
    throw std::runtime_error(
        "File transfer range exceeds its cursor or page policy");
  const auto length = std::min<std::uint64_t>(count, info->received - offset);
  Query part(
      database_,
      "SELECT substr(bytes,?,?) FROM file_transfers WHERE scope=? AND id=?");
  part.number(1, offset + 1);
  part.number(2, length);
  part.text(3, scope_);
  part.text(4, id);
  if (!part.row())
    throw std::runtime_error("File transfer part was not found");
  auto bytes = part.string(0);
  if (bytes.size() != length)
    throw std::runtime_error("File transfer storage is incomplete");
  return {*info, offset, std::move(bytes)};
}
FileTransferInfo FileTransferStore::Append(const std::string &id,
                                           std::uint64_t offset,
                                           std::string_view bytes) {
  auto info = Find(id);
  if (!info || !info->upload || info->closed)
    throw std::runtime_error("This upload is unavailable or closed");
  if (bytes.empty() || bytes.size() > limits_.transfer_chunk_bytes ||
      offset > info->received || offset > info->size ||
      bytes.size() > info->size - offset)
    throw std::runtime_error("Invalid upload chunk or cursor");
  if (offset < info->received) {
    if (bytes.size() > info->received - offset ||
        Read(id, offset, bytes.size()).bytes != bytes)
      throw std::runtime_error(
          "Repeated upload chunk differs from its saved bytes");
    return *info;
  }
  Transaction transaction(database_);
  sqlite3_int64 rowid;
  {
    Query row(database_,
              "SELECT rowid FROM file_transfers WHERE scope=? AND id=?");
    row.text(1, scope_);
    row.text(2, id);
    if (!row.row())
      throw std::runtime_error("Upload storage was not found");
    rowid = row.number(0);
  }
  {
    sqlite3_blob *raw = nullptr;
    check(sqlite3_blob_open(database_, "main", "file_transfers", "bytes", rowid,
                            1, &raw),
          database_);
    std::unique_ptr<sqlite3_blob, decltype(&sqlite3_blob_close)> blob(
        raw, sqlite3_blob_close);
    check(sqlite3_blob_write(blob.get(), bytes.data(),
                             static_cast<int>(bytes.size()),
                             static_cast<int>(offset)),
          database_);
    check(sqlite3_blob_close(blob.release()), database_);
  }
  Query update(database_,
               "UPDATE file_transfers SET received=? WHERE scope=? AND id=?");
  update.number(1, offset + bytes.size());
  update.text(2, scope_);
  update.text(3, id);
  update.row();
  transaction.commit();
  info->received += bytes.size();
  return *info;
}
FileSaveRequest FileTransferStore::Ready(const std::string &id) {
  const auto info = Find(id);
  if (!info || !info->upload || info->closed || info->received != info->size)
    throw std::runtime_error(
        "Upload is closed or has missing chunks; no save was started");
  Query row(database_,
            "SELECT bytes FROM file_transfers WHERE scope=? AND id=?");
  row.text(1, scope_);
  row.text(2, id);
  if (!row.row())
    throw std::runtime_error("Upload content was not found");
  auto bytes = row.string(0);
  if (bytes.size() != info->size || file_content_sha256(bytes) != info->sha256)
    throw std::runtime_error("Upload checksum differs; no save was started");
  return {id, info->revision, std::move(bytes), info->exists,
          info->permissions};
}
void FileTransferStore::ValidateSaved(const FileTransferInfo &info,
                                      const std::string &path,
                                      const FileSaveRequest &request) {
  if (!info.upload || info.path != path || info.id != request.operation_id ||
      info.revision != request.expected_revision ||
      info.exists != request.exists || info.size != request.bytes.size() ||
      info.sha256 != file_content_sha256(request.bytes) ||
      info.permissions != request.permissions)
    throw std::runtime_error(
        "File save differs from its retained upload intent");
}
bool FileTransferStore::AdmitSave(const std::string &path,
                                  const FileSaveRequest &request) {
  const auto info = Find(request.operation_id);
  if (!info)
    return true;
  ValidateSaved(*info, path, request);
  return !info->closed;
}
void FileTransferStore::Close(const std::string &id) {
  Query close(database_, "DELETE FROM file_transfers WHERE scope=? AND id=?");
  close.text(1, scope_);
  close.text(2, id);
  close.row();
}
void FileTransferStore::CloseUpload(const std::string &id) {
  const auto info = Find(id);
  if (info && info->upload)
    Close(id);
}
} // namespace naim::execution::detail
