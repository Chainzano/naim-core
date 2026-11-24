#include "naim/execution/detail/windows_support.h"
#include "naim/execution/task_files.h"
#include <aclapi.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <limits>
#include <memory>
#include <openssl/evp.h>
#include <stdexcept>

namespace naim::execution {
namespace {
namespace win = detail::windows;
// Private Head files keep their protected owner ACL. A file written inside an
// admitted task must also retain that task's inheritable package grants.
void inherit_task_access(HANDLE parent, HANDLE child, bool directory) {
  PSECURITY_DESCRIPTOR parent_descriptor = nullptr, child_descriptor = nullptr;
  PACL parent_acl = nullptr, child_acl = nullptr, combined = nullptr;
  struct Cleanup {
    PSECURITY_DESCRIPTOR &parent, &child;
    PACL &combined;
    ~Cleanup() {
      if (parent)
        LocalFree(parent);
      if (child)
        LocalFree(child);
      if (combined)
        LocalFree(combined);
    }
  } cleanup{parent_descriptor, child_descriptor, combined};
  auto status = GetSecurityInfo(parent, SE_FILE_OBJECT,
                                DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                &parent_acl, nullptr, &parent_descriptor);
  if (status != ERROR_SUCCESS)
    win::fail("The task parent ACL is unavailable", status);
  if (!parent_acl)
    throw std::runtime_error("The task parent has no ACL");
  std::vector<EXPLICIT_ACCESSW> grants;
  SID_IDENTIFIER_AUTHORITY authority = SECURITY_APP_PACKAGE_AUTHORITY;
  for (DWORD index = 0; index < parent_acl->AceCount; ++index) {
    void *raw = nullptr;
    if (!GetAce(parent_acl, index, &raw))
      win::fail("The task parent ACL entry is unavailable");
    const auto *header = static_cast<ACE_HEADER *>(raw);
    if ((header->AceType != ACCESS_ALLOWED_ACE_TYPE &&
         header->AceType != ACCESS_DENIED_ACE_TYPE) ||
        !(header->AceFlags &
          (directory ? OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE
                     : OBJECT_INHERIT_ACE)))
      continue;
    const auto *entry = static_cast<ACCESS_ALLOWED_ACE *>(raw);
    auto sid = const_cast<DWORD *>(&entry->SidStart);
    if (!IsValidSid(sid) || *GetSidSubAuthorityCount(sid) != 8 ||
        memcmp(GetSidIdentifierAuthority(sid), &authority, sizeof(authority)) ||
        *GetSidSubAuthority(sid, 0) != SECURITY_APP_PACKAGE_BASE_RID)
      continue;
    EXPLICIT_ACCESSW grant{};
    grant.grfAccessPermissions = entry->Mask;
    grant.grfAccessMode =
        header->AceType == ACCESS_ALLOWED_ACE_TYPE ? GRANT_ACCESS : DENY_ACCESS;
    if (directory) {
      grant.grfInheritance =
          header->AceFlags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE |
                              NO_PROPAGATE_INHERIT_ACE);
      if (!(header->AceFlags & CONTAINER_INHERIT_ACE))
        grant.grfInheritance |= INHERIT_ONLY_ACE;
      if (header->AceFlags & NO_PROPAGATE_INHERIT_ACE)
        grant.grfInheritance &= ~(OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE);
    }
    grant.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    grant.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
    grant.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);
    grants.push_back(grant);
  }
  if (grants.empty())
    return;
  status =
      GetSecurityInfo(child, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                      nullptr, &child_acl, nullptr, &child_descriptor);
  if (status != ERROR_SUCCESS || !child_acl)
    win::fail("The new task entry ACL is unavailable",
              status ? status : ERROR_INVALID_ACL);
  status = SetEntriesInAclW(static_cast<ULONG>(grants.size()), grants.data(),
                            child_acl, &combined);
  if (status == ERROR_SUCCESS)
    status = SetSecurityInfo(child, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                             nullptr, nullptr, combined, nullptr);
  if (status != ERROR_SUCCESS)
    win::fail("The new task entry access could not be retained", status);
}
bool equal(const std::filesystem::path &left,
           const std::filesystem::path &right) {
  const auto a = left.native(), b = right.native();
  return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(),
                              static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
bool within(const std::filesystem::path &path,
            const std::filesystem::path &parent) {
  return win::path_within(path, parent);
}
void active(const TaskFilePolicy &policy) {
  if (policy.cancellation.stop_requested() ||
      (policy.cancellation_probe && policy.cancellation_probe()))
    throw std::runtime_error("The file action was stopped");
}
void effect(const TaskFilePolicy &policy) {
  active(policy);
  if (policy.before_effect)
    policy.before_effect();
}
std::uintmax_t length(const BY_HANDLE_FILE_INFORMATION &state) {
  return (static_cast<std::uintmax_t>(state.nFileSizeHigh) << 32) |
         state.nFileSizeLow;
}
// True when the open file has no name any more because a rename replaced it.
bool replaced(HANDLE file) {
  return !GetFinalPathNameByHandleW(file, nullptr, 0,
                                    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS) &&
         GetLastError() == ERROR_NOT_FOUND;
}
void protect(HANDLE file, const TaskFilePolicy &policy, bool regular) {
  const auto metadata = win::information(file);
  if (regular && ((metadata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                  (metadata.nNumberOfLinks > 1 && !policy.allow_hard_links)))
    throw std::runtime_error(
        "A task file must be regular and needs a grant for hard links");
  const auto path = win::final_path(file);
  for (const auto &secret : policy.protected_paths) {
    if (secret.empty())
      continue;
    std::error_code error;
    const auto canonical = std::filesystem::weakly_canonical(secret, error);
    if (error)
      throw std::runtime_error("A protected path could not be checked");
    // Convert both paths to the same Windows namespace before comparison.
    const auto normalized =
        std::filesystem::path(L"\\\\?\\" + canonical.native());
    if (within(path, normalized))
      throw std::runtime_error(
          "Head credentials and control state are not task files");
    win::Handle other(CreateFileW(
        secret.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (other && win::identity(other.get()) == win::identity(file))
      throw std::runtime_error(
          "Head credentials and control state are not task files");
  }
}
struct Parent {
  std::vector<win::Handle> directories;
  std::wstring name;
  HANDLE directory() const { return directories.back().get(); }
};
Parent parent_directory(const std::filesystem::path &root,
                        const std::filesystem::path &target,
                        const TaskFilePolicy &policy, bool create = false,
                        bool missing_ok = false, bool write_parent = false) {
  active(policy);
  if (root.native().find(L'\0') != std::wstring::npos ||
      target.native().find(L'\0') != std::wstring::npos || !root.is_absolute())
    throw std::invalid_argument(
        "A task file needs an absolute source root and valid paths");
  const auto admitted = root.lexically_normal();
  const auto absolute =
      (target.is_absolute() ? target : admitted / target).lexically_normal();
  if (!within(absolute, admitted) || equal(absolute, admitted))
    throw std::runtime_error("A task file must be inside its admitted folder");
  auto selected = absolute.begin();
  for (auto part = admitted.begin(); part != admitted.end(); ++part)
    ++selected;
  std::vector<std::wstring> parts;
  for (; selected != absolute.end(); ++selected) {
    if (*selected == "." || selected->empty())
      continue;
    if (*selected == "..")
      throw std::runtime_error("A task file cannot leave its admitted folder");
    parts.push_back(selected->native());
  }
  if (parts.empty())
    throw std::runtime_error("A task file needs a name");
  const auto write_access =
      (create || write_parent) ? FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY : 0;
  Parent parent;
  parent.directories.push_back(win::open_directory(
      admitted, FILE_LIST_DIRECTORY | READ_CONTROL |
                    (parts.size() == 1 ? write_access : 0)));
  if (policy.expected_root_identity &&
      win::identity(parent.directory()) != *policy.expected_root_identity)
    throw std::runtime_error("The selected source folder was replaced");
  protect(parent.directory(), policy, false);
  for (std::size_t index = 0; index + 1 < parts.size(); ++index) {
    const auto access = FILE_LIST_DIRECTORY | READ_CONTROL |
                        (index + 2 == parts.size() ? write_access : 0);
    auto next = win::open_relative(parent.directory(), parts[index], access,
                                   true, false, false, true);
    if (!next && create) {
      effect(policy);
      next = win::open_relative(parent.directory(), parts[index],
                                access | WRITE_DAC, true, true);
      inherit_task_access(parent.directory(), next.get(), true);
    }
    if (!next && missing_ok)
      return {};
    if (!next)
      throw std::runtime_error("A task folder is unavailable");
    protect(next.get(), policy, false);
    parent.directories.push_back(std::move(next));
  }
  parent.name = parts.back();
  return parent;
}
void protect_directory(HANDLE directory, const TaskFilePolicy &policy) {
  const auto path = win::final_path(directory);
  for (const auto &secret : policy.protected_paths) {
    if (secret.empty())
      continue;
    const auto canonical = std::filesystem::weakly_canonical(secret);
    const auto normalized =
        std::filesystem::path(L"\\\\?\\" + canonical.native());
    if (within(normalized, path))
      throw std::runtime_error("A folder that contains private owner state "
                               "cannot be moved or removed");
  }
}
class Digest {
public:
  Digest() : context_(EVP_MD_CTX_new(), EVP_MD_CTX_free) {
    if (!context_ ||
        EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) != 1)
      throw std::runtime_error("File checksum setup failed");
  }
  void add(const char *bytes, std::size_t count) {
    if (EVP_DigestUpdate(context_.get(), bytes, count) != 1)
      throw std::runtime_error("File checksum update failed");
  }
  std::string finish() {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned count = 0;
    if (EVP_DigestFinal_ex(context_.get(), digest.data(), &count) != 1 ||
        count != 32)
      throw std::runtime_error("File checksum completion failed");
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (unsigned index = 0; index < count; ++index) {
      result += hex[digest[index] >> 4];
      result += hex[digest[index] & 15];
    }
    return result;
  }

private:
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context_;
};
template <class Consume>
void read(HANDLE file, std::uintmax_t max_bytes, std::stop_token cancellation,
          const std::function<bool()> &probe, Consume consume) {
  const auto before = win::information(file);
  const auto expected = length(before);
  if (expected > max_bytes)
    throw std::runtime_error("The task file exceeds the read limit");
  LARGE_INTEGER start{};
  if (!SetFilePointerEx(file, start, nullptr, FILE_BEGIN))
    win::fail("The task file could not be rewound");
  std::uintmax_t offset = 0;
  std::array<char, 65536> bytes{};
  while (offset < expected) {
    if ((cancellation.stop_requested() || (probe && probe())))
      throw std::runtime_error("The file action was stopped");
    DWORD count = 0;
    if (!ReadFile(file, bytes.data(),
                  static_cast<DWORD>(std::min<std::uintmax_t>(
                      bytes.size(), expected - offset)),
                  &count, nullptr) ||
        !count)
      throw std::runtime_error("The task file changed during the read");
    consume(bytes.data(), count);
    offset += count;
  }
  if ((cancellation.stop_requested() || (probe && probe())))
    throw std::runtime_error("The file action was stopped");
  const auto after = win::information(file);
  if (length(after) != expected ||
      CompareFileTime(&before.ftLastWriteTime, &after.ftLastWriteTime) != 0 ||
      before.nFileIndexHigh != after.nFileIndexHigh ||
      before.nFileIndexLow != after.nFileIndexLow)
    throw std::runtime_error("The task file changed during the read");
}
HANDLE native(int descriptor) {
  return reinterpret_cast<HANDLE>(::_get_osfhandle(descriptor));
}
unsigned mode(HANDLE file) {
  return (win::information(file).dwFileAttributes & FILE_ATTRIBUTE_READONLY)
             ? 0400
             : 0600;
}
} // namespace

std::string TaskFile::RootIdentity(const std::filesystem::path &root) {
  const auto directory = win::open_directory(root);
  return win::identity(directory.get());
}
TaskFile::TaskFile(const std::filesystem::path &root,
                   const std::filesystem::path &target,
                   const TaskFilePolicy &policy)
    : cancellation_(policy.cancellation),
      cancellation_probe_(policy.cancellation_probe) {
  auto parent = parent_directory(root, target, policy);
  // A writer replaces a file with a rename. A reader that opened the old file
  // then has no final path, and protect() fails with ERROR_NOT_FOUND. Open the
  // name again: it now refers to the new file.
  win::Handle file;
  for (int attempt = 1;; ++attempt) {
    file = win::open_relative(parent.directory(), parent.name, GENERIC_READ,
                              false, false, false, false, true,
                              policy.allow_concurrent_writes);
    try {
      protect(file.get(), policy, true);
      break;
    } catch (const std::runtime_error &) {
      if (attempt == 3 || !replaced(file.get()))
        throw;
    }
  }
  descriptor_ = ::_open_osfhandle(reinterpret_cast<intptr_t>(file.get()),
                                  _O_RDONLY | _O_BINARY | _O_NOINHERIT);
  if (descriptor_ < 0)
    throw std::runtime_error("The task file descriptor is unavailable");
  file.release();
  for (auto &directory : parent.directories)
    directory_handles_.push_back(directory.release());
}
TaskFile::~TaskFile() {
  if (descriptor_ >= 0)
    ::_close(descriptor_);
  for (const auto directory : directory_handles_)
    CloseHandle(directory);
  if (!snapshot_directory_.empty()) {
    std::error_code ignored;
    std::filesystem::remove_all(snapshot_directory_, ignored);
  }
}
int TaskFile::duplicate_descriptor() const {
  const auto result = ::_dup(descriptor_);
  if (result < 0)
    throw std::runtime_error("The pinned file descriptor could not be copied");
  if (::_lseeki64(result, 0, SEEK_SET) < 0) {
    ::_close(result);
    throw std::runtime_error("The pinned file could not be rewound");
  }
  return result;
}
std::filesystem::path TaskFile::descriptor_path() const {
  // Windows has no fd filesystem. Legacy path-only parsers receive a private
  // snapshot, never a new lookup of a source name that can be replaced.
  if (snapshot_directory_.empty()) {
    const auto directory =
        std::filesystem::temp_directory_path() / ("naim-file-" + win::nonce());
    win::PrivateSecurity security;
    if (!CreateDirectoryW(directory.c_str(), security.attributes()))
      win::fail("The private parser directory could not be created");
    try {
      copy_to_private(directory / "content", size());
    } catch (...) {
      std::error_code ignored;
      std::filesystem::remove_all(directory, ignored);
      throw;
    }
    snapshot_directory_ = directory;
  }
  return snapshot_directory_ / "content";
}
std::uintmax_t TaskFile::size() const {
  return length(win::information(native(descriptor_)));
}
unsigned TaskFile::mode() const {
  return naim::execution::mode(native(descriptor_));
}
std::string TaskFile::read_bytes(std::uintmax_t max_bytes) const {
  if (size() > std::numeric_limits<std::size_t>::max())
    throw std::runtime_error("The task file exceeds the address space");
  std::string result;
  read(native(descriptor_), max_bytes, cancellation_, cancellation_probe_,
       [&](const char *bytes, DWORD count) { result.append(bytes, count); });
  return result;
}
std::string TaskFile::content_sha256(std::uintmax_t max_bytes) const {
  Digest digest;
  read(native(descriptor_), max_bytes, cancellation_, cancellation_probe_,
       [&](const char *bytes, DWORD count) { digest.add(bytes, count); });
  return digest.finish();
}
void TaskFile::copy_to_private(const std::filesystem::path &destination,
                               std::uintmax_t max_bytes) const {
  auto parent =
      parent_directory(destination.parent_path(), destination.filename(), {},
                       false, false, true);
  auto file = win::open_relative(
      parent.directory(), parent.name,
      GENERIC_WRITE | DELETE | WRITE_DAC | READ_CONTROL, false, true, true);
  try {
    inherit_task_access(parent.directory(), file.get(), false);
    read(native(descriptor_), max_bytes, cancellation_, cancellation_probe_,
         [&](const char *bytes, DWORD count) {
           win::write_all(file.get(), bytes, count);
         });
    if (!FlushFileBuffers(file.get()))
      win::fail("The private checkpoint could not be committed");
  } catch (...) {
    win::remove_handle(file.get());
    throw;
  }
}
bool TaskFile::exists(const std::filesystem::path &root,
                      const std::filesystem::path &target,
                      const TaskFilePolicy &policy) {
  auto parent = parent_directory(root, target, policy, false, true);
  if (parent.directories.empty())
    return false;
  auto file = win::open_relative(parent.directory(), parent.name,
                                 FILE_READ_DATA, false, false, false, true);
  if (!file)
    return false;
  protect(file.get(), policy, true);
  return true;
}
void TaskFile::write(const std::filesystem::path &root,
                     const std::filesystem::path &target,
                     const std::string &content, const TaskFilePolicy &policy,
                     std::optional<unsigned> permissions) {
  if (permissions && *permissions > 0777)
    throw std::invalid_argument("File permissions cannot include special bits");
  auto parent = parent_directory(root, target, policy, true);
  auto previous =
      win::open_relative(parent.directory(), parent.name, FILE_READ_DATA, false,
                         false, false, true, true);
  if (previous)
    protect(previous.get(), policy, true);
  const auto temporary = L".maglev-write-" + win::wide(win::nonce());
  auto file = win::open_relative(
      parent.directory(), temporary,
      GENERIC_WRITE | DELETE | WRITE_DAC | READ_CONTROL, false, true, true);
  try {
    inherit_task_access(parent.directory(), file.get(), false);
    for (std::size_t offset = 0; offset < content.size();) {
      active(policy);
      const auto count = std::min<std::size_t>(65536, content.size() - offset);
      win::write_all(file.get(), content.data() + offset, count);
      offset += count;
    }
    if (!FlushFileBuffers(file.get()))
      win::fail("The task file could not be committed");
    const auto attributes = permissions.value_or(
        previous ? naim::execution::mode(previous.get()) : 0600);
    if (!(attributes & 0200)) {
      FILE_BASIC_INFO basic{};
      basic.FileAttributes = FILE_ATTRIBUTE_READONLY;
      if (!SetFileInformationByHandle(file.get(), FileBasicInfo, &basic,
                                      sizeof(basic)))
        win::fail("The task file permissions could not be set");
    }
    effect(policy);
    win::rename_relative(file.get(), parent.directory(), parent.name, true);
  } catch (...) {
    FILE_BASIC_INFO basic{};
    basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    SetFileInformationByHandle(file.get(), FileBasicInfo, &basic,
                               sizeof(basic));
    win::remove_handle(file.get());
    throw;
  }
}
void TaskFile::copy_from_private(const std::filesystem::path &root,
                                 const std::filesystem::path &target,
                                 const std::filesystem::path &source,
                                 const TaskFilePolicy &policy,
                                 std::uintmax_t max_bytes,
                                 std::optional<unsigned> permissions) {
  const TaskFile input(source.parent_path(), source.filename(), {});
  // This operation is bounded by the owner's file policy.
  write(root, target, input.read_bytes(max_bytes), policy, permissions);
}
void TaskFile::visit(const std::filesystem::path &root,
                     const std::filesystem::path &target,
                     const TaskFilePolicy &policy, const Visitor &visitor) {
  visit_entries(root, target, policy, [&](const TaskFileEntry &entry) {
    if (entry.kind == TaskFileKind::SymbolicLink ||
        entry.kind == TaskFileKind::Special)
      return false;
    return visitor(entry.path, entry.kind == TaskFileKind::Directory,
                   entry.size, entry.depth);
  });
}
void TaskFile::visit_entries(const std::filesystem::path &root,
                             const std::filesystem::path &target,
                             const TaskFilePolicy &policy,
                             const EntryVisitor &visitor) {
  const auto admitted = root.lexically_normal();
  win::Handle directory;
  std::vector<win::Handle> parents;
  auto path = admitted;
  if (target.empty() || target == "." ||
      equal(target.lexically_normal(), admitted)) {
    directory = win::open_directory(admitted);
    if (policy.expected_root_identity &&
        win::identity(directory.get()) != *policy.expected_root_identity)
      throw std::runtime_error("The selected source folder was replaced");
  } else {
    auto parent = parent_directory(root, target, policy);
    directory = win::open_relative(parent.directory(), parent.name,
                                   FILE_LIST_DIRECTORY, true);
    path =
        (target.is_absolute() ? target : admitted / target).lexically_normal();
    parents = std::move(parent.directories);
  }
  protect(directory.get(), policy, false);
  const auto walk = [&](auto &&self, HANDLE current,
                        const std::filesystem::path &folder,
                        std::size_t depth) -> void {
    alignas(FILE_ID_BOTH_DIR_INFO) std::array<unsigned char, 65536> buffer{};
    bool first = true;
    for (;;) {
      active(policy);
      if (!GetFileInformationByHandleEx(
              current,
              first ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo,
              buffer.data(), static_cast<DWORD>(buffer.size()))) {
        if (GetLastError() == ERROR_NO_MORE_FILES)
          break;
        win::fail("The task directory could not be read");
      }
      first = false;
      DWORD offset = 0;
      for (;;) {
        const auto *entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO *>(
            buffer.data() + offset);
        const std::wstring name(entry->FileName,
                                entry->FileNameLength / sizeof(wchar_t));
        if (name != L"." && name != L"..") {
          const auto child = folder / name;
          const bool reparse =
              (entry->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
          const bool is_directory =
              (entry->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
          if (reparse) {
            visitor({child, TaskFileKind::Special, 0, 0, {}, depth});
          } else {
            auto opened = win::open_relative(current, name,
                                             is_directory ? FILE_LIST_DIRECTORY
                                                          : FILE_READ_DATA,
                                             is_directory);
            protect(opened.get(), policy, !is_directory);
            const auto state = win::information(opened.get());
            TaskFileEntry record{
                child,
                is_directory ? TaskFileKind::Directory : TaskFileKind::Regular,
                is_directory ? 0 : length(state),
                is_directory ? 0700U : naim::execution::mode(opened.get()),
                {},
                depth};
            if (visitor(record) && is_directory)
              self(self, opened.get(), child, depth + 1);
          }
        }
        if (!entry->NextEntryOffset)
          break;
        offset += entry->NextEntryOffset;
      }
    }
  };
  walk(walk, directory.get(), path, 0);
}
void TaskFile::create_directory(const std::filesystem::path &root,
                                const std::filesystem::path &target,
                                const TaskFilePolicy &policy) {
  auto parent = parent_directory(root, target, policy, true);
  effect(policy);
  auto directory = win::open_relative(
      parent.directory(), parent.name,
      FILE_LIST_DIRECTORY | READ_CONTROL | WRITE_DAC, true, true);
  inherit_task_access(parent.directory(), directory.get(), true);
  protect(directory.get(), policy, false);
}
void TaskFile::rename(const std::filesystem::path &root,
                      const std::filesystem::path &target,
                      const std::filesystem::path &destination,
                      const TaskFilePolicy &policy) {
  auto source = parent_directory(root, target, policy);
  auto parent = parent_directory(root, destination, policy, false, false, true);
  win::Handle file;
  try {
    file = win::open_relative(source.directory(), source.name, DELETE, false);
  } catch (const std::runtime_error &) {
    file = win::open_relative(source.directory(), source.name,
                              DELETE | FILE_LIST_DIRECTORY, true);
  }
  if (!file)
    throw std::runtime_error("The task entry is unavailable");
  const bool directory = (win::information(file.get()).dwFileAttributes &
                          FILE_ATTRIBUTE_DIRECTORY) != 0;
  protect(file.get(), policy, !directory);
  if (directory)
    protect_directory(file.get(), policy);
  effect(policy);
  win::rename_relative(file.get(), parent.directory(), parent.name, false);
}
void TaskFile::remove(const std::filesystem::path &root,
                      const std::filesystem::path &target,
                      const TaskFilePolicy &policy) {
  auto parent = parent_directory(root, target, policy);
  win::Handle file;
  // Query the type through the pinned directory; no path is reopened after
  // admission.
  try {
    file = win::open_relative(parent.directory(), parent.name, DELETE, false);
  } catch (const std::runtime_error &) {
    file = win::open_relative(parent.directory(), parent.name,
                              DELETE | FILE_LIST_DIRECTORY, true);
  }
  const bool directory = (win::information(file.get()).dwFileAttributes &
                          FILE_ATTRIBUTE_DIRECTORY) != 0;
  protect(file.get(), policy, !directory);
  if (directory)
    protect_directory(file.get(), policy);
  effect(policy);
  win::remove_handle(file.get());
}
} // namespace naim::execution
