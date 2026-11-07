#include "naim/execution/workspace_import.h"
#include "naim/execution/detail/path_codec.h"
#include "naim/execution/workspace_file_protocol.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#if defined(_WIN32)
#include "naim/execution/detail/windows_support.h"
#else
#include <fcntl.h>
#endif
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#if !defined(_WIN32)
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <vector>

namespace naim::execution {
namespace {
std::mutex imports_mutex;
constexpr char reserved[] = ".maglev-device-imports";
void private_directory(const std::filesystem::path &path) {
#if defined(_WIN32)
  detail::windows::private_directory(path);
#else
  if (!std::filesystem::exists(path) && ::mkdir(path.c_str(), 0700) != 0)
    throw std::runtime_error("Cannot create the private import directory");
  struct stat metadata{};
  if (::lstat(path.c_str(), &metadata) != 0 || !S_ISDIR(metadata.st_mode) ||
      metadata.st_uid != ::geteuid() || (metadata.st_mode & 0077) != 0 ||
      std::filesystem::canonical(path) != path)
    throw std::runtime_error("Imports require private real owner directories");
#endif
}
std::string string(const Json &object, const char *field,
                   std::size_t max = 512) {
  const auto value = object.at(field).get<std::string>();
  if (value.empty() || value.size() > max ||
      value.find('\0') != std::string::npos)
    throw std::invalid_argument(std::string("Invalid project import field: ") +
                                field);
  return value;
}
std::uint64_t number(const Json &object, const char *field,
                     std::uint64_t maximum) {
  const auto &value = object.at(field);
  if (!value.is_number_integer() ||
      (!value.is_number_unsigned() && value.get<std::int64_t>() < 0) ||
      value.get<std::uint64_t>() > maximum)
    throw std::invalid_argument(
        std::string("Invalid project import counter: ") + field);
  return value.get<std::uint64_t>();
}
std::string hash(const Json &object, const char *field) {
  const auto value = string(object, field, 64);
  if (value.size() != 64 ||
      value.find_first_not_of("0123456789abcdef") != std::string::npos)
    throw std::invalid_argument("An import requires exact SHA-256 values");
  return value;
}
std::string id(const Json &object, const char *field) {
  const auto value = string(object, field, 128);
  if (value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRST"
                              "UVWXYZ0123456789-_.") != std::string::npos)
    throw std::invalid_argument("Invalid import operation identity");
  if (std::string_view(field) == "importId" &&
      (value.size() != 71 || !value.starts_with("import-") ||
       value.substr(7).find_first_not_of("0123456789abcdef") !=
           std::string::npos))
    throw std::invalid_argument("Select a retained import identity");
  return value;
}
std::filesystem::path relative(const std::string &value) {
  const auto path = detail::path_from_bytes(value);
  if (value.empty() || value.size() > 8192 ||
      value.find('\0') != std::string::npos || path.is_absolute() ||
      path != path.lexically_normal() || path == ".")
    throw std::invalid_argument("Import names must be exact relative paths");
  for (const auto &part : path)
    if (part == ".." || part.empty())
      throw std::invalid_argument("An import path cannot escape its source");
  return path;
}
Json transfer(const FileTransferInfo &info, const WorkspaceFileLimits &limits) {
  return {{"operationId", info.id},
          {"path", info.path},
          {"received", info.received},
          {"size", info.size},
          {"sha256", info.sha256},
          {"closed", info.closed},
          {"chunkBytes", limits.transfer_chunk_bytes}};
}
#if defined(_WIN32)
class ImportLock {
public:
  explicit ImportLock(const std::filesystem::path &state)
      : lock_(state / "import.lock") {}

private:
  detail::windows::FileLock lock_;
};
#else
class ImportLock {
public:
  explicit ImportLock(const std::filesystem::path &state) {
    fd = ::open((state / "import.lock").c_str(),
                O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    struct stat metadata{};
    if (fd < 0 || ::fstat(fd, &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
        metadata.st_uid != ::geteuid() || metadata.st_nlink != 1 ||
        (metadata.st_mode & 0077) != 0) {
      if (fd >= 0)
        ::close(fd);
      throw std::runtime_error("The private import lock is unavailable");
    }
    if (::flock(fd, LOCK_EX) != 0) {
      ::close(fd);
      throw std::runtime_error("Cannot lock the source import owner");
    }
  }
  ~ImportLock() {
    ::flock(fd, LOCK_UN);
    ::close(fd);
  }
  ImportLock(const ImportLock &) = delete;
  ImportLock &operator=(const ImportLock &) = delete;

private:
  int fd;
};
#endif
void complete(const FileSaveReceipt &receipt) {
  if (!receipt.execution_finished || receipt.effect != FileSaveEffect::Applied)
    throw std::runtime_error(
        "The imported file has no applied exact-byte receipt");
}
} // namespace

struct WorkspaceImports::Impl {
  std::filesystem::path state, base, logical;
  std::string principal, user;
  TaskCopyLimits limits;
  std::size_t retained_imports;
  Impl(std::filesystem::path private_state, std::filesystem::path owner,
       std::filesystem::path head, std::string subject, TaskCopyLimits policy,
       std::size_t capacity)
      : state(std::move(private_state)), base(std::move(owner) / reserved),
        logical(std::move(head)), principal(std::move(subject)),
        user(workspace_file_content_sha256(principal)), limits(policy),
        retained_imports(capacity) {
    if (principal.empty() || !state.is_absolute() || !base.is_absolute() ||
        !logical.is_absolute() || !limits.file_bytes || !limits.total_bytes ||
        !limits.entries || !limits.manifest_bytes || !retained_imports ||
        limits.file_bytes >
            static_cast<std::uintmax_t>(std::numeric_limits<off_t>::max()) ||
        limits.manifest_bytes > 64ULL * 1024 * 1024)
      throw std::invalid_argument(
          "Imports need trusted roots, principal and storage policy");
    private_directory(state);
    private_directory(base);
    private_directory(base / user);
  }
  std::filesystem::path control(const std::string &import) const {
    return state / import;
  }
  std::filesystem::path source(const std::string &import) const {
    return base / user / import;
  }
  Json record(const std::string &import) const {
    const auto root = control(import);
    if (!std::filesystem::is_directory(root))
      throw std::invalid_argument(
          "The import is unavailable for this source and user");
    const auto value =
        Json::parse(TaskFile(root, "record.json", {}).read_bytes(128 * 1024));
    if (value.at("id") != import || value.at("principal") != principal ||
        value.at("logicalRoot") != logical.string())
      throw std::invalid_argument("The import belongs to another owner scope");
    return value;
  }
  void save(const Json &row) const {
    TaskFile::write(control(row.at("id").get<std::string>()), "record.json",
                    row.dump(), {}, 0600);
  }
  Json view(const Json &row) const {
    Json result = row;
    result.erase("principal");
    result.erase("fingerprint");
    result.erase("logicalRoot");
    result["policy"] = {{"fileBytes", limits.file_bytes},
                        {"totalBytes", limits.total_bytes},
                        {"entries", limits.entries},
                        {"manifestBytes", limits.manifest_bytes},
                        {"reserveBytes", limits.reserve_bytes},
                        {"retainedImports", retained_imports}};
    if (row.at("status") == "committed")
      result["logicalWorkspace"] =
          (logical / reserved / user / row.at("id").get<std::string>())
              .generic_string();
    return result;
  }
  WorkspaceFileLimits file_limits() const {
    WorkspaceFileLimits value;
    value.file_bytes =
        std::min<std::uintmax_t>(limits.manifest_bytes, 64ULL * 1024 * 1024);
    value.transfer_bytes = limits.total_bytes;
    value.checkpoint_bytes = limits.total_bytes;
    return value;
  }
  WorkspaceFiles manifest_owner(const std::string &import) const {
    auto policy = file_limits();
    policy.file_bytes = limits.manifest_bytes;
    return WorkspaceFiles(control(import) / "metadata",
                          control(import) / "manifest-journal", principal, {},
                          policy);
  }
  void storage(std::uint64_t incoming) const {
    const auto available = std::min(std::filesystem::space(state).available,
                                    std::filesystem::space(base).available);
    if (incoming > (std::numeric_limits<std::uintmax_t>::max() -
                    limits.reserve_bytes) /
                       3 ||
        available < incoming * 3 + limits.reserve_bytes)
      throw std::runtime_error("Import storage reserve is unavailable");
  }
  Json manifest(const std::string &import) const {
    const TaskFile file(control(import) / "metadata", "manifest.json", {});
    const auto row = record(import);
    if (file.size() != row.at("manifestSize").get<std::uint64_t>() ||
        file.content_sha256(limits.manifest_bytes) !=
            row.at("manifestSha256").get<std::string>())
      throw std::runtime_error("The retained import manifest changed");
    return Json::parse(file.read_bytes(limits.manifest_bytes));
  }
  Json file_transfer(const std::string &import, const Json &entry,
                     const std::string &operation, const Json &argument) const {
    const auto path = relative(entry.at("path").get<std::string>());
    const auto key = workspace_file_content_sha256(path.generic_string());
    const auto transfer_name = key + ".json";
    const auto upload_name = key + ".part";
    const auto staging = control(import) / "uploads";
    private_directory(staging);
    const auto size = entry.at("size").get<std::uint64_t>();
    const auto sha = entry.at("sha256").get<std::string>();
    Json transfer_row;
    if (TaskFile::exists(staging, transfer_name, {}))
      transfer_row = Json::parse(
          TaskFile(staging, transfer_name, {}).read_bytes(128 * 1024));
    auto persist = [&] {
      TaskFile::write(staging, transfer_name, transfer_row.dump(), {}, 0600);
    };
    auto applied = [&] {
      if (!TaskFile::exists(source(import), path, {}))
        return false;
      const TaskFile target(source(import), path, {});
      return target.size() == size &&
             target.content_sha256(limits.file_bytes) == sha;
    };
    if (!transfer_row.is_null()) {
      if (transfer_row.at("path") != path.generic_string() ||
          transfer_row.at("size") != size || transfer_row.at("sha256") != sha)
        throw std::invalid_argument("The retained import file intent changed");
      if (transfer_row.at("status") == "committing") {
        if (applied()) {
          transfer_row["status"] = "applied";
          persist();
        } else if (TaskFile::exists(source(import), path, {}))
          throw std::runtime_error(
              "The imported file effect requires reconciliation");
      }
      if (transfer_row.at("status") == "applied") {
        if (!applied())
          throw std::runtime_error(
              "A committed imported file changed before publication");
        return {{"applied", true},
                {"path", path.generic_string()},
                {"size", size},
                {"sha256", sha}};
      }
    }
    if (operation == "source_import_file_begin") {
      if (transfer_row.is_null()) {
        if (TaskFile::exists(source(import), path, {}))
          throw std::runtime_error(
              "An unrecorded imported file already exists");
        storage(size);
        transfer_row = {{"path", path.generic_string()},
                        {"size", size},
                        {"sha256", sha},
                        {"received", 0},
                        {"status", "staging"}};
        // The private part file is not a published project entry.
        if (TaskFile::exists(staging, upload_name, {}))
          throw std::runtime_error(
              "An unrecorded private upload already exists");
        TaskFile::write(staging, upload_name, "", {}, 0600);
        persist();
      }
      return {{"transfer",
               {{"path", path.generic_string()},
                {"size", size},
                {"sha256", sha},
                {"received", transfer_row.at("received")},
                {"chunkBytes", 256 * 1024}}}};
    }
    if (transfer_row.is_null())
      throw std::invalid_argument(
          "Begin the exact imported file transfer first");
    if (operation == "source_import_file_part") {
      const auto bytes =
          decode_binary_base64(string(argument, "contentBase64", 512 * 1024));
      const auto offset = number(argument, "offset", size);
      if (bytes.empty() || bytes.size() > 256 * 1024 ||
          bytes.size() > size - offset)
        throw std::invalid_argument(
            "An import chunk exceeds its admitted file range");
      const auto file_path = staging / upload_name;
#if defined(_WIN32)
      namespace win = detail::windows;
      auto directory = win::open_directory(staging);
      auto file = win::open_relative(directory.get(), win::wide(upload_name),
                                     GENERIC_READ | GENERIC_WRITE, false);
      const auto metadata = win::information(file.get());
      if (metadata.nNumberOfLinks != 1)
        throw std::runtime_error(
            "The private import upload cannot be a hard link");
      const auto actual =
          (std::uint64_t(metadata.nFileSizeHigh) << 32) | metadata.nFileSizeLow;
      const auto recorded = transfer_row.at("received").get<std::uint64_t>();
      if (actual > size || actual < recorded || offset > recorded ||
          (offset < recorded && bytes.size() > recorded - offset))
        throw std::invalid_argument("The import chunk is out of order");
      const auto previous_size =
          std::min<std::uint64_t>(bytes.size(), actual - offset);
      LARGE_INTEGER position{};
      position.QuadPart = static_cast<LONGLONG>(offset);
      if (!SetFilePointerEx(file.get(), position, nullptr, FILE_BEGIN))
        win::fail("The private import offset is unavailable");
      std::string previous(static_cast<std::size_t>(previous_size), '\0');
      DWORD read = 0;
      if (previous_size &&
          (!ReadFile(file.get(), previous.data(),
                     static_cast<DWORD>(previous.size()), &read, nullptr) ||
           read != previous.size() ||
           previous != bytes.substr(0, previous_size)))
        throw std::invalid_argument(
            "An import chunk retry has different exact bytes");
      if (offset == recorded) {
        if (actual > offset + bytes.size())
          throw std::invalid_argument(
              "The private import tail belongs to another chunk");
        win::write_all(file.get(), bytes.data() + previous_size,
                       bytes.size() - previous_size);
      }
      if (!FlushFileBuffers(file.get()))
        win::fail("The private import chunk could not be retained");
      transfer_row["received"] = std::max(recorded, offset + bytes.size());
      persist();
#else
      const auto descriptor =
          ::open(file_path.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC);
      struct stat metadata{};
      if (descriptor < 0 || ::fstat(descriptor, &metadata) != 0 ||
          !S_ISREG(metadata.st_mode) || metadata.st_nlink != 1 ||
          metadata.st_size < 0) {
        if (descriptor >= 0)
          ::close(descriptor);
        throw std::runtime_error("The private import upload is unavailable");
      }
      try {
        const auto actual = static_cast<std::uint64_t>(metadata.st_size);
        const auto recorded = transfer_row.at("received").get<std::uint64_t>();
        if (actual > size || actual < recorded || offset > recorded)
          throw std::invalid_argument("The import chunk is out of order");
        if (offset < recorded && bytes.size() > recorded - offset)
          throw std::invalid_argument(
              "An import retry overlaps an admitted chunk boundary");
        const auto previous_size =
            std::min<std::uint64_t>(bytes.size(), actual - offset);
        std::string previous(previous_size, '\0');
        if (previous_size &&
            (::pread(descriptor, previous.data(), previous.size(),
                     static_cast<off_t>(offset)) !=
                 static_cast<ssize_t>(previous.size()) ||
             previous != bytes.substr(0, previous_size)))
          throw std::invalid_argument(
              "An import chunk retry has different exact bytes");
        // A process can stop after a partial pwrite and before its metadata
        // receipt. Check that exact prefix, then append only its missing bytes.
        if (offset == recorded) {
          if (actual > offset + bytes.size())
            throw std::invalid_argument(
                "The private import tail belongs to another chunk");
          std::size_t written = previous_size;
          while (written < bytes.size()) {
            const auto count = ::pwrite(descriptor, bytes.data() + written,
                                        bytes.size() - written,
                                        static_cast<off_t>(offset + written));
            if (count < 0 && errno == EINTR)
              continue;
            if (count <= 0)
              throw std::runtime_error("Cannot write the private import chunk");
            written += static_cast<std::size_t>(count);
          }
        }
        if (::fsync(descriptor) != 0)
          throw std::runtime_error("Cannot retain the private import chunk");
        transfer_row["received"] = std::max(recorded, offset + bytes.size());
        persist();
        ::close(descriptor);
      } catch (...) {
        ::close(descriptor);
        throw;
      }
#endif
      return {{"transfer",
               {{"received", transfer_row.at("received")},
                {"size", size},
                {"chunkBytes", 256 * 1024}}}};
    }
    if (operation != "source_import_file_commit")
      throw std::invalid_argument("Unknown import file operation");
    const TaskFile input(staging, upload_name, {});
    if (input.size() != size || input.content_sha256(limits.file_bytes) != sha)
      throw std::runtime_error(
          "The complete import upload differs from its manifest");
    if (TaskFile::exists(source(import), path, {}))
      throw std::runtime_error(
          "The imported destination changed before commit");
    transfer_row["status"] = "committing";
    persist(); // Retain the intent before changing a source entry.
    const auto mode = entry.value("permissions", Json{});
    TaskFile::copy_from_private(source(import), path, staging / upload_name, {},
                                limits.file_bytes,
                                mode.is_null() ? 0644U : mode.get<unsigned>());
    if (!applied())
      throw std::runtime_error("The imported file has no exact readback");
    transfer_row["status"] = "applied";
    persist();
    return {{"applied", true},
            {"path", path.generic_string()},
            {"size", size},
            {"sha256", sha}};
  }
  Json validate_manifest(const Json &row, const Json &document) const {
    if (document.at("schema") != "maglev.device-project-manifest.v1" ||
        document.at("format") != row.at("format") ||
        document.at("resourceIdentity") != row.at("resourceIdentity") ||
        !document.at("entries").is_array() ||
        document.at("entries").size() > limits.entries)
      throw std::invalid_argument(
          "The project manifest differs from its admitted source");
    std::map<std::filesystem::path, std::string> names;
    std::uint64_t total = 0;
    bool modes = true, links = false;
    for (const auto &entry : document.at("entries")) {
      const auto path = relative(string(entry, "path", 8192));
      if (static_cast<std::size_t>(std::distance(path.begin(), path.end())) >
              limits.depth ||
          !names.emplace(path, string(entry, "kind", 32)).second)
        throw std::invalid_argument(
            "The project has a duplicate name or exceeds depth policy");
      const auto kind = entry.at("kind").get<std::string>();
      if (!entry.contains("permissions") || entry.at("permissions").is_null())
        modes = false;
      else
        (void)number(entry, "permissions", 0777);
      if (kind == "file") {
        const auto size = number(entry, "size", limits.file_bytes);
        if (size > limits.total_bytes - total)
          throw std::invalid_argument(
              "The project exceeds its total byte policy");
        total += size;
        (void)hash(entry, "sha256");
      } else if (kind == "symlink") {
#if defined(_WIN32)
        throw std::invalid_argument("A Windows import with symbolic links "
                                    "needs a separate resource grant");
#endif
        const auto target =
            std::filesystem::path(string(entry, "target", 8192));
        if (target.is_absolute())
          throw std::invalid_argument(
              "An absolute project link needs a separate resource grant");
        const auto resolved = (path.parent_path() / target).lexically_normal();
        if (resolved.empty() || resolved.is_absolute() ||
            *resolved.begin() == "..")
          throw std::invalid_argument(
              "A project link leaves the granted source");
        links = true;
      } else if (kind != "directory")
        throw std::invalid_argument("The source contains unavailable entries; "
                                    "select the additional resources");
    }
    for (const auto &[path, kind] : names) {
      (void)kind;
      for (auto parent = path.parent_path(); !parent.empty();
           parent = parent.parent_path()) {
        const auto found = names.find(parent);
        if (found == names.end() || found->second != "directory")
          throw std::invalid_argument(
              "Each imported parent must be an explicit directory");
      }
    }
    if (row.at("format") == "git_bundle" &&
        (names.size() != 1 || !names.contains("repository.bundle") ||
         names.at("repository.bundle") != "file"))
      throw std::invalid_argument(
          "Git bundle import requires one exact repository.bundle file");
    return {{"entries", names.size()},
            {"totalBytes", total},
            {"posixModes", modes},
            {"symlinks", links},
            {"history", row.at("format") == "git_bundle" ? "bundle_unverified"
                                                         : "not_verified"},
            {"snapshot", "per_file"},
            {"sourceChangedDuringTransfer", "not_globally_observed"}};
  }
};

bool is_workspace_import_operation(std::string_view operation) {
  constexpr std::string_view names[]{
      "source_import_begin",         "source_import_state",
      "source_import_abort",         "source_import_manifest_begin",
      "source_import_manifest_part", "source_import_manifest_commit",
      "source_import_file_begin",    "source_import_file_part",
      "source_import_file_commit",   "source_import_commit"};
  return std::find(std::begin(names), std::end(names), operation) !=
         std::end(names);
}
WorkspaceImports::WorkspaceImports(std::filesystem::path state,
                                   std::filesystem::path owner,
                                   std::filesystem::path logical,
                                   std::string principal, TaskCopyLimits limits,
                                   std::size_t retained_imports)
    : impl_(std::make_unique<Impl>(std::move(state), std::move(owner),
                                   std::move(logical), std::move(principal),
                                   limits, retained_imports)) {}
WorkspaceImports::~WorkspaceImports() = default;
const std::filesystem::path &WorkspaceImports::ProtectedRoot() const {
  return impl_->base;
}
bool WorkspaceImports::IsCommittedSource(
    const std::filesystem::path &path) const {
  const std::lock_guard lock(imports_mutex);
  if (path.parent_path() != impl_->base / impl_->user)
    return false;
  try {
    const auto imported =
        id(Json{{"importId", path.filename().string()}}, "importId");
    return impl_->record(imported).at("status") == "committed" &&
           std::filesystem::canonical(path) == path;
  } catch (...) {
    return false;
  }
}
Json WorkspaceImports::Call(const std::string &operation, const Json &argument,
                            bool approved) {
  const std::lock_guard lock(imports_mutex);
  auto &owner = *impl_;
  const ImportLock process_lock(owner.state);
  if (!is_workspace_import_operation(operation) || !argument.is_object())
    throw std::invalid_argument("Unknown project import operation");
  if (operation == "source_import_begin") {
    if (!approved)
      throw std::invalid_argument("Review project transfer before import");
    const auto operation_id = id(argument, "operationId");
    const auto imported =
        "import-" + workspace_file_content_sha256(operation_id);
    const auto fingerprint = workspace_file_content_sha256(argument.dump());
    if (std::filesystem::is_directory(owner.control(imported))) {
      const auto previous = owner.record(imported);
      if (previous.at("fingerprint") != fingerprint)
        throw std::invalid_argument(
            "The import operation has different immutable inputs");
      return owner.view(previous);
    }
    const auto count =
        std::count_if(std::filesystem::directory_iterator(owner.state),
                      std::filesystem::directory_iterator{},
                      [](const auto &entry) { return entry.is_directory(); });
    if (static_cast<std::size_t>(count) >= owner.retained_imports)
      throw std::runtime_error(
          "The retained project import limit has been reached");
    const auto format = string(argument, "format", 32);
    if (format != "file_tree" && format != "git_bundle")
      throw std::invalid_argument("Select file_tree or git_bundle import");
    Json row{
        {"id", imported},
        {"schema", "naim.workspace-import.v1"},
        {"principal", owner.principal},
        {"logicalRoot", owner.logical.string()},
        {"fingerprint", fingerprint},
        {"operationId", operation_id},
        {"format", format},
        {"grantId", string(argument, "grantId", 160)},
        {"grantRevision", number(argument, "grantRevision",
                                 std::numeric_limits<std::uint64_t>::max())},
        {"resourceIdentity", string(argument, "resourceIdentity", 1024)},
        {"manifestSha256", hash(argument, "manifestSha256")},
        {"manifestSize",
         number(argument, "manifestSize", owner.limits.manifest_bytes)},
        {"status", "manifest_required"}};
    if (row.at("grantRevision") == 0 || row.at("manifestSize") == 0)
      throw std::invalid_argument(
          "An import requires a captured grant revision and manifest");
    owner.storage(row.at("manifestSize").get<std::uint64_t>());
    private_directory(owner.control(imported));
    private_directory(owner.control(imported) / "metadata");
    private_directory(owner.source(imported));
    if (!std::filesystem::is_empty(owner.source(imported)))
      throw std::runtime_error(
          "An unrecorded project import directory is not empty");
    owner.save(row);
    return owner.view(row);
  }
  const auto imported = id(argument, "importId");
  auto row = owner.record(imported);
  if (operation == "source_import_state")
    return owner.view(row);
  if (operation == "source_import_abort") {
    if (row.at("status") != "committed") {
      row["status"] = "aborted";
      owner.save(row);
    }
    return owner.view(row);
  }
  if (row.at("status") == "aborted")
    throw std::invalid_argument("The import was closed without publication");
  if (row.at("status") == "committed") {
    if (operation == "source_import_commit")
      return owner.view(row);
    throw std::invalid_argument(
        "A published import cannot receive new file data");
  }
  if (operation.starts_with("source_import_manifest_")) {
    auto files = owner.manifest_owner(imported);
    const auto op_id = imported + "-manifest";
    if (operation == "source_import_manifest_begin") {
      const auto baseline = files.Read("manifest.json");
      if (baseline.exists) {
        complete(files.Receipt(op_id));
        (void)owner.manifest(imported);
        return {{"applied", true}};
      }
      owner.storage(row.at("manifestSize").get<std::uint64_t>());
      const auto info = files.BeginUpload(
          "manifest.json",
          {op_id, baseline.revision,
           row.at("manifestSha256").get<std::string>(),
           row.at("manifestSize").get<std::uint64_t>(), true, 0600});
      return {{"transfer", transfer(info, files.Limits())}};
    }
    if (operation == "source_import_manifest_part")
      return {
          {"transfer",
           transfer(files.Upload(
                        op_id,
                        number(argument, "offset", owner.limits.manifest_bytes),
                        decode_binary_base64(
                            string(argument, "contentBase64", 512 * 1024))),
                    files.Limits())}};
    complete(files.CommitUpload(op_id));
    const auto document = owner.manifest(imported);
    row["coverage"] = owner.validate_manifest(row, document);
    std::vector<std::filesystem::path> directories;
    for (const auto &entry : document.at("entries"))
      if (entry.at("kind") == "directory")
        directories.push_back(relative(entry.at("path").get<std::string>()));
    std::sort(directories.begin(), directories.end());
    for (const auto &path : directories)
      private_directory(owner.source(imported) / path);
    row["status"] = "files_required";
    owner.save(row);
    return owner.view(row);
  }
  if (row.at("status") != "files_required")
    throw std::invalid_argument("Commit the exact project manifest first");
  const auto document = owner.manifest(imported);
  if (operation.starts_with("source_import_file_")) {
    const auto selected = relative(string(argument, "path", 8192));
    const auto &entries = document.at("entries");
    const auto found =
        std::find_if(entries.begin(), entries.end(), [&](const Json &entry) {
          return entry.at("path") == selected.generic_string() &&
                 entry.at("kind") == "file";
        });
    if (found == entries.end())
      throw std::invalid_argument(
          "Only a manifest file may receive imported bytes");
    return owner.file_transfer(imported, *found, operation, argument);
  }
  if (operation == "source_import_commit") {
    // No execution owner can use this source before this verification succeeds.
    for (const auto &entry : document.at("entries")) {
      const auto path = relative(entry.at("path").get<std::string>());
      if (entry.at("kind") == "file") {
        const TaskFile file(owner.source(imported), path, {});
        if (file.size() != entry.at("size").get<std::uint64_t>() ||
            file.content_sha256(owner.limits.file_bytes) !=
                entry.at("sha256").get<std::string>())
          throw std::runtime_error(
              "Imported file bytes differ from the exact manifest");
      } else if (entry.at("kind") == "symlink") {
        const auto destination = owner.source(imported) / path;
        if (!std::filesystem::is_symlink(
                std::filesystem::symlink_status(destination)))
          std::filesystem::create_symlink(entry.at("target").get<std::string>(),
                                          destination);
        if (std::filesystem::read_symlink(destination) !=
            entry.at("target").get<std::string>())
          throw std::runtime_error("The imported link target changed");
      }
    }
    std::map<std::string, std::string> expected;
    for (const auto &entry : document.at("entries"))
      expected.emplace(entry.at("path").get<std::string>(),
                       entry.at("kind").get<std::string>());
    std::size_t observed = 0;
    TaskFile::visit_entries(
        owner.source(imported), ".", {}, [&](const TaskFileEntry &entry) {
          const auto name =
              entry.path.lexically_relative(owner.source(imported))
                  .generic_string();
          const auto found = expected.find(name);
          const std::string kind =
              entry.kind == TaskFileKind::Regular        ? "file"
              : entry.kind == TaskFileKind::Directory    ? "directory"
              : entry.kind == TaskFileKind::SymbolicLink ? "symlink"
                                                         : "special";
          if (found == expected.end() || found->second != kind)
            throw std::runtime_error(
                "Imported names or entry types differ from the manifest");
          ++observed;
          return true;
        });
    if (observed != expected.size())
      throw std::runtime_error("The imported source omits a manifest entry");
#if !defined(_WIN32)
    for (auto it = document.at("entries").rbegin();
         it != document.at("entries").rend(); ++it)
      if (it->at("kind") == "directory" && it->contains("permissions") &&
          !it->at("permissions").is_null() &&
          ::chmod((owner.source(imported) / it->at("path").get<std::string>())
                      .c_str(),
                  it->at("permissions").get<unsigned>()) != 0)
        throw std::runtime_error(
            "Cannot retain the imported directory permissions");
#endif
    row["status"] = "committed";
    owner.save(row);
    return owner.view(row);
  }
  throw std::invalid_argument("Unsupported project import transition");
}
} // namespace naim::execution
