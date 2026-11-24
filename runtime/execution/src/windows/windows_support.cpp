#include "naim/execution/detail/windows_support.h"
#if defined(_WIN32)
#include "naim/execution/workspace_file_protocol.h"
#include <aclapi.h>
#include <algorithm>
#include <array>
#include <climits>
#include <cstring>
#include <cwchar>
#include <limits>
#include <openssl/rand.h>
#include <sddl.h>
#include <stdexcept>
#include <winternl.h>

namespace naim::execution::detail::windows {
namespace {
// A sharing violation is retried for at most about 100 ms.
constexpr int sharing_attempts = 20;
constexpr DWORD sharing_wait_ms = 5;
} // namespace
void fail(const char *operation, DWORD code) {
  throw std::runtime_error(std::string(operation) + " (Windows error " +
                           std::to_string(code) + ")");
}
std::wstring wide(const std::string &text) {
  if (text.empty())
    return {};
  if (text.size() > INT_MAX)
    throw std::invalid_argument("UTF-8 text exceeds the conversion limit");
  const auto count =
      MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                          static_cast<int>(text.size()), nullptr, 0);
  if (!count)
    fail("Invalid UTF-8 text");
  std::wstring result(count, L'\0');
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                           static_cast<int>(text.size()), result.data(), count))
    fail("UTF-8 conversion failed");
  return result;
}
std::string utf8(const std::wstring &text) {
  if (text.empty())
    return {};
  if (text.size() > INT_MAX)
    throw std::invalid_argument("Windows text exceeds the conversion limit");
  const auto count = WideCharToMultiByte(
      CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
      nullptr, 0, nullptr, nullptr);
  if (!count)
    fail("Invalid Windows Unicode text");
  std::string result(count, '\0');
  if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                           static_cast<int>(text.size()), result.data(), count,
                           nullptr, nullptr))
    fail("Windows text conversion failed");
  return result;
}
std::string token_user_sid(HANDLE token) {
  DWORD count = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &count);
  if (!count)
    fail("User token size is unavailable");
  std::vector<unsigned char> bytes(count);
  if (!GetTokenInformation(token, TokenUser, bytes.data(), count, &count))
    fail("User token is unavailable");
  LPWSTR text = nullptr;
  if (!ConvertSidToStringSidW(
          reinterpret_cast<TOKEN_USER *>(bytes.data())->User.Sid, &text))
    fail("User SID is unavailable");
  const std::wstring value(text);
  LocalFree(text);
  return utf8(value);
}
std::string current_user_sid() {
  HANDLE raw = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw))
    fail("Process identity is unavailable");
  Handle token(raw);
  return token_user_sid(token.get());
}
BY_HANDLE_FILE_INFORMATION information(HANDLE file) {
  BY_HANDLE_FILE_INFORMATION result{};
  if (GetFileType(file) != FILE_TYPE_DISK ||
      !GetFileInformationByHandle(file, &result))
    fail("File metadata is unavailable");
  if ((result.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
    throw std::runtime_error(
        "Reparse points require a separate resource grant");
  return result;
}
std::filesystem::path final_path(HANDLE file) {
  const auto size = GetFinalPathNameByHandleW(
      file, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (!size)
    fail("The opened file path is unavailable");
  std::wstring result(size, L'\0');
  const auto count = GetFinalPathNameByHandleW(
      file, result.data(), size, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (!count || count >= size)
    fail("The opened file path changed");
  result.resize(count);
  return result;
}
std::string identity(HANDLE file) {
  const auto state = information(file);
  FILE_ID_INFO id{};
  if (!GetFileInformationByHandleEx(file, FileIdInfo, &id, sizeof(id)))
    fail("Stable file identity is unavailable");
  std::string bytes(reinterpret_cast<const char *>(&id.VolumeSerialNumber),
                    sizeof(id.VolumeSerialNumber));
  bytes.append(reinterpret_cast<const char *>(id.FileId.Identifier),
               sizeof(id.FileId.Identifier));
  bytes.append(reinterpret_cast<const char *>(&state.ftCreationTime),
               sizeof(state.ftCreationTime));
  return workspace_file_content_sha256(bytes);
}
std::string nonce() {
  std::array<unsigned char, 16> bytes{};
  if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1)
    throw std::runtime_error("Private file entropy is unavailable");
  std::string value;
  constexpr char hex[] = "0123456789abcdef";
  for (const auto byte : bytes) {
    value += hex[byte >> 4];
    value += hex[byte & 15];
  }
  return value;
}
bool path_within(const std::filesystem::path &path,
                 const std::filesystem::path &root) {
  const auto normalized_path =
      std::filesystem::path(path).lexically_normal().make_preferred();
  const auto normalized_root =
      std::filesystem::path(root).lexically_normal().make_preferred();
  auto part = normalized_path.begin();
  for (const auto &component : normalized_root) {
    if (part == normalized_path.end() ||
        CompareStringOrdinal(part->c_str(), -1, component.c_str(), -1, TRUE) !=
            CSTR_EQUAL)
      return false;
    ++part;
  }
  return true;
}
std::filesystem::path system_directory() {
  std::wstring directory(32768, L'\0');
  const auto count = GetSystemDirectoryW(directory.data(),
                                         static_cast<UINT>(directory.size()));
  if (!count || count >= directory.size())
    fail("The Windows system directory is unavailable");
  directory.resize(count);
  return directory;
}
bool same_path(const std::filesystem::path &left,
               const std::filesystem::path &right) {
  return path_within(left, right) && path_within(right, left);
}
PrivateSecurity::PrivateSecurity() {
  const auto text =
      wide("O:" + current_user_sid() + "D:P(A;OICI;FA;;;" + current_user_sid() +
           ")(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)");
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          text.c_str(), SDDL_REVISION_1, &descriptor_, nullptr))
    fail("Private security descriptor is unavailable");
  attributes_ = {sizeof(SECURITY_ATTRIBUTES), descriptor_, FALSE};
}
PrivateSecurity::~PrivateSecurity() {
  if (descriptor_)
    LocalFree(descriptor_);
}
FileLock::FileLock(const std::filesystem::path &path, bool wait) {
  auto parent = open_directory(path.parent_path(),
                               FILE_TRAVERSE | FILE_ADD_FILE | READ_CONTROL);
  require_private(parent.get());
  file_ = open_relative(parent.get(), path.filename().native(),
                        GENERIC_READ | GENERIC_WRITE | WRITE_DAC, false, true,
                        false, false, false, true);
  if (!file_)
    fail("The private owner lock is unavailable");
  if (information(file_.get()).nNumberOfLinks != 1)
    throw std::runtime_error(
        "The private owner lock is unavailable or is a hard link");
  secure(file_.get());
  OVERLAPPED position{};
  if (!LockFileEx(file_.get(),
                  LOCKFILE_EXCLUSIVE_LOCK |
                      (wait ? 0 : LOCKFILE_FAIL_IMMEDIATELY),
                  0, MAXDWORD, MAXDWORD, &position)) {
    if (!wait && GetLastError() == ERROR_LOCK_VIOLATION)
      return;
    fail("The private owner lock could not be acquired");
  }
  owned_ = true;
}
void secure(HANDLE file) {
  information(file);
  PrivateSecurity security;
  BOOL present = FALSE, inherited = FALSE;
  PACL acl = nullptr;
  if (!GetSecurityDescriptorDacl(security.descriptor(), &present, &acl,
                                 &inherited) ||
      !present || !acl)
    fail("Private file ACL is unavailable");
  const auto status = SetSecurityInfo(file, SE_FILE_OBJECT,
                                      DACL_SECURITY_INFORMATION |
                                          PROTECTED_DACL_SECURITY_INFORMATION,
                                      nullptr, nullptr, acl, nullptr);
  if (status != ERROR_SUCCESS)
    fail("Private file ACL could not be set", status);
  require_private(file);
}
void require_private(HANDLE file) {
  const auto metadata = information(file);
  PSECURITY_DESCRIPTOR raw = nullptr;
  PSID owner = nullptr;
  PACL acl = nullptr;
  const auto status =
      GetSecurityInfo(file, SE_FILE_OBJECT,
                      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                      &owner, nullptr, &acl, nullptr, &raw);
  if (status != ERROR_SUCCESS)
    fail("Private file ACL could not be read", status);
  struct Cleanup {
    PSECURITY_DESCRIPTOR value;
    ~Cleanup() { LocalFree(value); }
  } cleanup{raw};
  PSID expected = nullptr;
  const auto sid_text = wide(current_user_sid());
  if (!ConvertStringSidToSidW(sid_text.c_str(), &expected))
    fail("Private owner SID is invalid");
  struct SidCleanup {
    PSID value;
    ~SidCleanup() { LocalFree(value); }
  } sid_cleanup{expected};
  if (!owner || !EqualSid(owner, expected) || !acl)
    throw std::runtime_error(
        "Private state belongs to another user or has no access boundary");
  SECURITY_DESCRIPTOR_CONTROL control{};
  DWORD revision = 0;
  if (!GetSecurityDescriptorControl(raw, &control, &revision) ||
      !(control & SE_DACL_PROTECTED))
    throw std::runtime_error("Private state must have a protected ACL");
  std::array<unsigned char, SECURITY_MAX_SID_SIZE> system{}, admins{};
  DWORD system_size = static_cast<DWORD>(system.size()),
        admins_size = static_cast<DWORD>(admins.size());
  if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, system.data(),
                          &system_size) ||
      !CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admins.data(),
                          &admins_size))
    fail("System identity is unavailable");
  bool user_access = false;
  for (DWORD index = 0; index < acl->AceCount; ++index) {
    void *raw_ace = nullptr;
    if (!GetAce(acl, index, &raw_ace))
      fail("Private ACL entry is unavailable");
    const auto *header = static_cast<ACE_HEADER *>(raw_ace);
    if (header->AceType == ACCESS_DENIED_ACE_TYPE)
      continue;
    if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
      throw std::runtime_error(
          "Private state contains an unsupported ACL entry");
    const auto *ace = static_cast<ACCESS_ALLOWED_ACE *>(raw_ace);
    auto sid = const_cast<DWORD *>(&ace->SidStart);
    SID_IDENTIFIER_AUTHORITY application_authority =
        SECURITY_APP_PACKAGE_AUTHORITY;
    const bool traversal_only =
        (metadata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
        (ace->Mask == FILE_TRAVERSE ||
         ace->Mask == (FILE_TRAVERSE | FILE_READ_ATTRIBUTES)) &&
        !(header->AceFlags &
          (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE | INHERIT_ONLY_ACE)) &&
        IsValidSid(sid) && *GetSidSubAuthorityCount(sid) == 8 &&
        memcmp(GetSidIdentifierAuthority(sid), &application_authority,
               sizeof(application_authority)) == 0 &&
        *GetSidSubAuthority(sid, 0) == SECURITY_APP_PACKAGE_BASE_RID;
    if (!EqualSid(sid, expected) && !EqualSid(sid, system.data()) &&
        !EqualSid(sid, admins.data()) && !traversal_only)
      throw std::runtime_error(
          "Private state is accessible to another principal");
    if (EqualSid(sid, expected) && !(header->AceFlags & INHERIT_ONLY_ACE) &&
        ((ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS ||
         (ace->Mask & GENERIC_ALL)))
      user_access = true;
  }
  if (!user_access)
    throw std::runtime_error("Private state has no full owner access");
}
Handle open_directory(const std::filesystem::path &path,
                      ACCESS_MASK requested_access) {
  if (!path.is_absolute() || path.native().find(L'\0') != std::wstring::npos ||
      path.root_name().native().starts_with(L"\\\\"))
    throw std::invalid_argument("Select an absolute local source directory");
  const auto normal = path.lexically_normal();
  Handle result(CreateFileW(
      normal.root_path().c_str(), FILE_TRAVERSE | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (!result ||
      !(information(result.get()).dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
    fail("The selected directory is unavailable");
  std::vector<std::filesystem::path> parts;
  for (const auto &part : normal.relative_path())
    if (!part.empty() && part != ".")
      parts.push_back(part);
  for (std::size_t index = 0; index < parts.size(); ++index) {
    const auto access =
        index + 1 == parts.size() ? requested_access : FILE_TRAVERSE;
    result = open_relative(result.get(), parts[index].native(), access, true);
  }
  return result;
}
void private_directory(const std::filesystem::path &path) {
  if (!path.is_absolute() || path != path.lexically_normal())
    throw std::invalid_argument(
        "Private storage requires an absolute normal path");
  if (path.parent_path() == path)
    throw std::invalid_argument("Private storage cannot be a drive root");
  std::error_code error;
  if (!std::filesystem::exists(path.parent_path(), error)) {
    if (error)
      throw std::runtime_error(
          "The private directory parent could not be checked");
    private_directory(path.parent_path());
  }
  auto parent =
      open_directory(path.parent_path(), FILE_TRAVERSE | FILE_ADD_SUBDIRECTORY);
  auto directory =
      open_relative(parent.get(), path.filename().native(),
                    FILE_LIST_DIRECTORY | WRITE_DAC | READ_CONTROL, true, true);
  if (!directory || !(information(directory.get()).dwFileAttributes &
                      FILE_ATTRIBUTE_DIRECTORY))
    fail("Private directory is unavailable");
  try {
    require_private(directory.get());
  } catch (const std::runtime_error &) {
    secure(directory.get());
  }
}
Handle open_relative(HANDLE parent, const std::wstring &name,
                     ACCESS_MASK access, bool directory, bool create,
                     bool exclusive, bool allow_missing, bool delete_share,
                     bool write_share) {
  if (name.empty() || name == L"." || name == L".." ||
      name.find_first_of(L"\\/:\0", 0, 4) != std::wstring::npos ||
      name.back() == L'.' || name.back() == L' ' || name.size() > 32760)
    throw std::invalid_argument("Invalid task path component");
  using Create = decltype(&NtCreateFile);
  static const auto create_file = reinterpret_cast<Create>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile"));
  using Error = ULONG(WINAPI *)(NTSTATUS);
  static const auto to_error = reinterpret_cast<Error>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
  if (!create_file || !to_error)
    throw std::runtime_error("Relative native file access is unavailable");
  UNICODE_STRING text{static_cast<USHORT>(name.size() * sizeof(wchar_t)),
                      static_cast<USHORT>(name.size() * sizeof(wchar_t)),
                      const_cast<PWSTR>(name.data())};
  PrivateSecurity security;
  OBJECT_ATTRIBUTES attributes{};
  attributes.Length = sizeof(attributes);
  attributes.RootDirectory = parent;
  attributes.ObjectName = &text;
  attributes.Attributes = 0x40; // OBJ_CASE_INSENSITIVE
  if (create)
    attributes.SecurityDescriptor = security.descriptor();
  IO_STATUS_BLOCK result{};
  HANDLE raw = INVALID_HANDLE_VALUE;
  const ULONG options =
      0x00200000 | 0x20 |
      (directory ? 0x1 : 0x40); // REPARSE_POINT, SYNCHRONOUS_IO_NONALERT,
                                // DIRECTORY/NON_DIRECTORY
  const auto sharing =
      directory ? FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
                : FILE_SHARE_READ | (delete_share ? FILE_SHARE_DELETE : 0) |
                      (write_share ? FILE_SHARE_WRITE : 0);
  // Another process can hold the name for a short time: a writer between its
  // rename and close, or a scanner. Retry a sharing violation briefly.
  NTSTATUS status = 0;
  for (int attempt = 1;; ++attempt) {
    status = create_file(&raw, access | SYNCHRONIZE | FILE_READ_ATTRIBUTES,
                         &attributes, &result, nullptr, FILE_ATTRIBUTE_NORMAL,
                         sharing, create ? (exclusive ? 2UL : 3UL) : 1UL,
                         options, nullptr, 0);
    if (status >= 0 || attempt == sharing_attempts ||
        to_error(status) != ERROR_SHARING_VIOLATION)
      break;
    Sleep(sharing_wait_ms);
  }
  if (status < 0) {
    const auto error = to_error(status);
    if (allow_missing &&
        (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND))
      return {};
    fail(("Relative task file access failed: " + utf8(name)).c_str(), error);
  }
  Handle handle(raw);
  const auto state = information(handle.get());
  if (directory != ((state.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0))
    throw std::runtime_error("The task entry has a different type");
  return handle;
}
void write_all(HANDLE file, const char *bytes, std::size_t count) {
  while (count) {
    DWORD written = 0;
    const auto chunk = static_cast<DWORD>(std::min<std::size_t>(count, 65536));
    if (!WriteFile(file, bytes, chunk, &written, nullptr) || !written)
      fail("Private file write failed");
    bytes += written;
    count -= written;
  }
}
void rename_relative(HANDLE file, HANDLE parent, const std::wstring &name,
                     bool replace) {
  std::vector<unsigned char> storage(sizeof(FILE_RENAME_INFO) +
                                     name.size() * sizeof(wchar_t));
  auto *rename = reinterpret_cast<FILE_RENAME_INFO *>(storage.data());
  rename->Flags =
      (replace ? 1UL : 0UL) | 2UL; // REPLACE_IF_EXISTS, POSIX_SEMANTICS
  rename->RootDirectory = parent;
  rename->FileNameLength = static_cast<DWORD>(name.size() * sizeof(wchar_t));
  std::copy(name.begin(), name.end(), rename->FileName);
  using SetInformation = NTSTATUS(NTAPI *)(HANDLE, PIO_STATUS_BLOCK, PVOID,
                                           ULONG, FILE_INFORMATION_CLASS);
  static const auto set_information = reinterpret_cast<SetInformation>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile"));
  if (!set_information)
    throw std::runtime_error("Relative native rename is unavailable");
  using Error = ULONG(WINAPI *)(NTSTATUS);
  static const auto to_error = reinterpret_cast<Error>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
  NTSTATUS status = 0;
  for (int attempt = 1;; ++attempt) {
    IO_STATUS_BLOCK result{};
    status = set_information(
        file, &result, rename, static_cast<ULONG>(storage.size()),
        static_cast<FILE_INFORMATION_CLASS>(65)); // FileRenameInformationEx
    // A reader or scanner can hold the replaced file without delete sharing
    // for a short time. Retry that sharing violation briefly.
    if (status >= 0 || !to_error || attempt == sharing_attempts ||
        to_error(status) != ERROR_SHARING_VIOLATION)
      break;
    Sleep(sharing_wait_ms);
  }
  if (status < 0)
    fail("The task file could not be published",
         to_error ? to_error(status) : ERROR_GEN_FAILURE);
}
void remove_handle(HANDLE file) {
  FILE_DISPOSITION_INFO disposition{TRUE};
  if (!SetFileInformationByHandle(file, FileDispositionInfo, &disposition,
                                  sizeof(disposition)))
    fail("The task entry could not be removed");
}
std::wstring quote_argument(const std::wstring &argument) {
  if (!argument.empty() &&
      argument.find_first_of(L" \t\n\v\"") == std::wstring::npos)
    return argument;
  std::wstring result = L"\"";
  std::size_t slashes = 0;
  for (const auto ch : argument) {
    if (ch == L'\\') {
      ++slashes;
      continue;
    }
    result.append(slashes * (ch == L'"' ? 2 : 1) + (ch == L'"' ? 1 : 0), L'\\');
    slashes = 0;
    result += ch;
  }
  result.append(slashes * 2, L'\\');
  return result + L'"';
}
void spawn_detached(const std::filesystem::path &executable,
                    const std::vector<std::string> &arguments,
                    const std::filesystem::path &directory,
                    const std::map<std::string, std::string> &environment,
                    bool inherit_environment) {
  if (!executable.is_absolute() || !directory.is_absolute() ||
      executable.native().find(L'\0') != std::wstring::npos ||
      directory.native().find(L'\0') != std::wstring::npos)
    throw std::invalid_argument(
        "A detached owner requires absolute valid paths");
  std::wstring command = quote_argument(executable.native());
  for (const auto &argument : arguments) {
    if (argument.find('\0') != std::string::npos)
      throw std::invalid_argument("An owner argument contains a null byte");
    command += L" " + quote_argument(wide(argument));
  }
  struct Less {
    bool operator()(const std::wstring &a, const std::wstring &b) const {
      return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) ==
             CSTR_LESS_THAN;
    }
  };
  std::map<std::wstring, std::wstring, Less> entries;
  if (inherit_environment) {
    auto *block = GetEnvironmentStringsW();
    if (!block)
      fail("The owner environment is unavailable");
    for (auto *entry = block; *entry; entry += wcslen(entry) + 1) {
      const std::wstring value(entry);
      const auto split = value.find(L'=', 1);
      if (split != std::wstring::npos)
        entries[value.substr(0, split)] = value.substr(split + 1);
    }
    FreeEnvironmentStringsW(block);
  }
  for (const auto &[name, value] : environment) {
    if (name.empty() || name.find_first_of("=\0", 0, 2) != std::string::npos ||
        value.find('\0') != std::string::npos)
      throw std::invalid_argument("An owner environment entry is invalid");
    entries[wide(name)] = wide(value);
  }
  std::vector<wchar_t> block;
  for (const auto &[name, value] : entries) {
    const auto entry = name + L"=" + value;
    block.insert(block.end(), entry.begin(), entry.end());
    block.push_back(L'\0');
  }
  block.push_back(L'\0');
  if (entries.empty())
    block.push_back(L'\0');
  BOOL in_job = FALSE;
  if (!IsProcessInJob(GetCurrentProcess(), nullptr, &in_job))
    fail("The owner launch job could not be checked");
  // The owner leaves the job of this process only when that job allows it.
  // A job without JOB_OBJECT_LIMIT_BREAKAWAY_OK refuses the flag with
  // ERROR_ACCESS_DENIED, and an outer nested job can refuse it too. In both
  // cases the owner starts inside the job instead of not starting.
  bool breakaway = false;
  if (in_job) {
    JOBOBJECT_BASIC_LIMIT_INFORMATION limits{};
    if (QueryInformationJobObject(nullptr, JobObjectBasicLimitInformation,
                                  &limits, sizeof(limits), nullptr))
      breakaway =
          (limits.LimitFlags & JOB_OBJECT_LIMIT_BREAKAWAY_OK) != 0 &&
          (limits.LimitFlags & JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK) == 0;
  }
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  PROCESS_INFORMATION child{};
  const DWORD flags =
      DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT;
  const auto start = [&](DWORD creation_flags) {
    return CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr,
                          FALSE, creation_flags, block.data(),
                          directory.c_str(), &startup, &child);
  };
  BOOL started = start(flags | (breakaway ? CREATE_BREAKAWAY_FROM_JOB : 0));
  if (!started && breakaway && GetLastError() == ERROR_ACCESS_DENIED)
    started = start(flags);
  if (!started)
    fail("The independent execution owner could not be started");
  Handle process(child.hProcess), thread(child.hThread);
}
} // namespace naim::execution::detail::windows
#endif
