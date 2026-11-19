#include "naim/execution/windows_sandbox.h"
#include "naim/execution/detail/windows_process.h"
#include "naim/execution/detail/windows_support.h"
#include "naim/execution/task_files.h"
#include "naim/execution/workspace_file_protocol.h"
#include <aclapi.h>
#include <algorithm>
#include <mutex>
#include <sddl.h>
#include <shlobj.h>
#include <stdexcept>
#include <userenv.h>

namespace naim::execution {
namespace {
namespace win = detail::windows;
bool within(const std::filesystem::path &path,
            const std::filesystem::path &root) {
  return win::path_within(path, root);
}
bool same_path(const std::filesystem::path &left,
               const std::filesystem::path &right) {
  return within(left, right) && within(right, left);
}
// A folder that is not propagated gets a non-inheritable entry for that folder
// only. SetSecurityInfo would also update every child object below it, which
// for an ancestor means unrelated repositories and user data.
void capability(HANDLE file, PSID sid, DWORD access, bool inherit,
                bool revoke = false, bool propagate = true) {
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  PACL previous = nullptr;
  const auto queried =
      GetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                      nullptr, &previous, nullptr, &descriptor);
  if (queried != ERROR_SUCCESS)
    win::fail("Task runtime ACL is unavailable", queried);
  struct Guard {
    void *value;
    ~Guard() {
      if (value)
        LocalFree(value);
    }
  } previous_guard{descriptor};
  if (!previous)
    throw std::runtime_error("Task runtime requires an explicit ACL");
  EXPLICIT_ACCESSW entry{};
  entry.grfAccessPermissions = access;
  entry.grfAccessMode = revoke ? REVOKE_ACCESS : GRANT_ACCESS;
  entry.grfInheritance =
      inherit ? SUB_CONTAINERS_AND_OBJECTS_INHERIT : NO_INHERITANCE;
  entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  entry.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
  entry.Trustee.ptstrName = static_cast<LPWSTR>(sid);
  PACL next = nullptr;
  const auto composed = SetEntriesInAclW(1, &entry, previous, &next);
  if (composed != ERROR_SUCCESS)
    win::fail("Task runtime ACL could not be composed", composed);
  Guard next_guard{next};
  if (!propagate) {
    constexpr SECURITY_DESCRIPTOR_CONTROL kept =
        SE_DACL_AUTO_INHERITED | SE_DACL_PROTECTED;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    SECURITY_DESCRIPTOR written{};
    if (!GetSecurityDescriptorControl(descriptor, &control, &revision) ||
        !InitializeSecurityDescriptor(&written, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorDacl(&written, TRUE, next, FALSE) ||
        !SetSecurityDescriptorControl(&written, kept, control & kept) ||
        !SetKernelObjectSecurity(file, DACL_SECURITY_INFORMATION, &written))
      win::fail("Task runtime access could not be set");
    return;
  }
  const auto changed =
      SetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                      nullptr, next, nullptr);
  if (changed != ERROR_SUCCESS)
    win::fail("Task runtime access could not be set", changed);
}
void low_integrity(HANDLE file) {
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"S:(ML;OICI;NW;;;LW)", SDDL_REVISION_1, &descriptor, nullptr))
    win::fail("Task integrity label is unavailable");
  struct Guard {
    void *value;
    ~Guard() { LocalFree(value); }
  } guard{descriptor};
  PACL label = nullptr;
  BOOL present = FALSE, inherited = FALSE;
  if (!GetSecurityDescriptorSacl(descriptor, &present, &label, &inherited) ||
      !present)
    win::fail("Task integrity ACL is unavailable");
  const auto status =
      SetSecurityInfo(file, SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr,
                      nullptr, nullptr, label);
  if (status != ERROR_SUCCESS)
    win::fail("Task integrity label could not be set", status);
}
} // namespace
struct WindowsSandbox::Impl {
  WindowsSandboxScope scope;
  std::wstring profile;
  std::string sid_text, version = "Windows AppContainer v1";
  PSID sid = nullptr;
  std::unique_ptr<win::FileLock> lease;
  std::filesystem::path acl_lock;
  struct Resource {
    std::filesystem::path path;
    std::string identity;
    bool propagate;
  };
  std::vector<Resource> resources;
  std::mutex mutex;
  explicit Impl(WindowsSandboxScope settings) : scope(std::move(settings)) {
    if (scope.task_id.empty() || scope.task_id.size() > 128 ||
        scope.task_id.find('\0') != std::string::npos ||
        !scope.workspace.is_absolute() ||
        !same_path(scope.workspace,
                   std::filesystem::canonical(scope.workspace)) ||
        scope.runtime_limit.count() < 0 ||
        (scope.access != ProcessResourceAccess::Observe &&
         scope.access != ProcessResourceAccess::Change))
      throw std::invalid_argument("Invalid native Windows task scope");
    (void)win::open_directory(scope.workspace);
    profile = L"naim.task." +
              win::wide(workspace_file_content_sha256(
                            win::current_user_sid() + ":" + scope.task_id +
                            ":" + win::utf8(scope.workspace.native()))
                            .substr(0, 48));
    lease = std::make_unique<win::FileLock>(
        scope.workspace.parent_path() / (profile + L".lock"), false);
    if (!*lease)
      throw std::runtime_error(
          "This AppContainer task already has a live owner");
    const auto created = CreateAppContainerProfile(
        profile.c_str(), L"NAIM private task", L"Isolated NAIM task execution",
        nullptr, 0, &sid);
    if (created == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
      const auto derived =
          DeriveAppContainerSidFromAppContainerName(profile.c_str(), &sid);
      if (FAILED(derived))
        win::fail("Task AppContainer identity is unavailable",
                  static_cast<DWORD>(derived));
    } else if (FAILED(created))
      win::fail("Task AppContainer could not be created",
                static_cast<DWORD>(created));
    try {
      LPWSTR text = nullptr;
      if (!ConvertSidToStringSidW(sid, &text))
        win::fail("Task AppContainer SID is unavailable");
      sid_text = win::utf8(text);
      LocalFree(text);
      PWSTR local_data = nullptr;
      const auto local_status = SHGetKnownFolderPath(
          FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local_data);
      if (FAILED(local_status))
        win::fail("The task user profile is unavailable",
                  static_cast<DWORD>(local_status));
      scope.environment["LOCALAPPDATA"] = win::utf8(local_data);
      acl_lock = std::filesystem::path(local_data) / "NAIM" / "Execution" /
                 "runtime-acl.lock";
      CoTaskMemFree(local_data);
      win::private_directory(acl_lock.parent_path());
      std::wstring system(32768, L'\0');
      const auto system_size =
          GetWindowsDirectoryW(system.data(), static_cast<UINT>(system.size()));
      if (!system_size || system_size >= system.size())
        win::fail("The Windows runtime root is unavailable");
      system.resize(system_size);
      scope.environment["SystemRoot"] = win::utf8(system);
      scope.environment["SystemDrive"] =
          win::utf8(std::filesystem::path(system).root_name().native());
      PWSTR profile_data = nullptr;
      const auto profile_status =
          GetAppContainerFolderPath(win::wide(sid_text).c_str(), &profile_data);
      if (FAILED(profile_status))
        win::fail("The private task profile is unavailable",
                  static_cast<DWORD>(profile_status));
      const std::filesystem::path profile_folder(profile_data);
      CoTaskMemFree(profile_data);
      const auto temporary = profile_folder / "Temp";
      if (!CreateDirectoryW(temporary.c_str(), nullptr) &&
          GetLastError() != ERROR_ALREADY_EXISTS)
        win::fail("The private task temporary folder is unavailable");
      scope.environment["TEMP"] = win::utf8(temporary.native());
      scope.environment["TMP"] = scope.environment["TEMP"];
      scope.environment["USERPROFILE"] = win::utf8(profile_folder.native());
      // Independent task owners share runtime ACLs. Serialize their complete
      // read/modify/write sequences so one owner cannot discard another SID.
      win::FileLock permissions(acl_lock);
      grant_tree(scope.workspace,
                 scope.access == ProcessResourceAccess::Change);
      for (const auto &runtime : scope.runtime) {
        if (!runtime.source.is_absolute() ||
            !same_path(runtime.source, runtime.destination) ||
            !same_path(runtime.source,
                       std::filesystem::canonical(runtime.source)) ||
            within(scope.workspace, runtime.source) ||
            within(runtime.source, scope.workspace))
          throw std::invalid_argument("Windows runtime folders must be exact, "
                                      "trusted and separate from task data");
        // Windows maintains its own read/execute ACLs. Never change system
        // file ownership, labels or access entries for a task.
        if (win::path_within(runtime.source, win::system_directory()))
          continue;
        grant_tree(runtime.source, false);
      }
    } catch (...) {
      revoke();
      FreeSid(sid);
      sid = nullptr;
      DeleteAppContainerProfile(profile.c_str());
      throw;
    }
  }
  ~Impl() {
    revoke();
    if (sid)
      FreeSid(sid);
    DeleteAppContainerProfile(profile.c_str());
  }
  void grant(const std::filesystem::path &path, DWORD access, bool inherit,
             bool low, bool ancestor = false) {
    // Request no access that share modes check. A process whose current
    // folder is an ancestor holds a handle without delete sharing, so an open
    // that includes DELETE (for example MAXIMUM_ALLOWED) fails with error 32.
    win::Handle file(CreateFileW(
        path.c_str(),
        READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES |
            (low ? WRITE_OWNER : 0),
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!file)
      win::fail(("The task runtime resource is unavailable: " +
                 win::utf8(path.native()))
                    .c_str());
    const auto state = win::information(file.get());
    if (!(state.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
        state.nNumberOfLinks != 1)
      throw std::runtime_error("Task runtime files cannot be hard links");
    const auto id = win::identity(file.get());
    if (std::any_of(
            resources.begin(), resources.end(),
            [&](const auto &resource) { return resource.identity == id; }))
      return;
    // The root grant propagates through ordinary runtime files. Avoid adding
    // another explicit ACE, and another recursive ACL update, at every level.
    // Protected task-copy entries still need an explicit package grant.
    PSECURITY_DESCRIPTOR inherited_descriptor = nullptr;
    PACL inherited_acl = nullptr;
    const auto queried = GetSecurityInfo(
        file.get(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
        &inherited_acl, nullptr, &inherited_descriptor);
    if (queried != ERROR_SUCCESS)
      win::fail("The inherited runtime ACL is unavailable", queried);
    bool inherited_access = false;
    if (inherited_acl)
      for (DWORD index = 0; index < inherited_acl->AceCount; ++index) {
        void *raw = nullptr;
        if (!GetAce(inherited_acl, index, &raw)) {
          LocalFree(inherited_descriptor);
          win::fail("The inherited runtime ACL entry is unavailable");
        }
        const auto *header = static_cast<ACE_HEADER *>(raw);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
          continue;
        const auto *entry = static_cast<ACCESS_ALLOWED_ACE *>(raw);
        auto entry_sid = const_cast<DWORD *>(&entry->SidStart);
        if (EqualSid(entry_sid, sid) && (header->AceFlags & INHERITED_ACE) &&
            !(header->AceFlags & INHERIT_ONLY_ACE) &&
            (entry->Mask & access) == access &&
            (!inherit || (header->AceFlags &
                          (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)) ==
                             (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)))
          inherited_access = true;
      }
    LocalFree(inherited_descriptor);
    if (inherited_access && !low)
      return;
    capability(file.get(), sid, access, inherit, false, !ancestor);
    resources.push_back({path, id, !ancestor});
    if (low)
      low_integrity(file.get());
  }
  void grant_tree(const std::filesystem::path &root, bool changing) {
    // Git for Windows reads ancestor attributes to resolve its working path.
    // These entries permit traversal and metadata, never directory listing or
    // file contents. Every task data file has its own ACL.
    for (auto parent = root.parent_path(); parent != parent.parent_path();
         parent = parent.parent_path()) {
      win::Handle directory(CreateFileW(
          parent.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
          OPEN_EXISTING,
          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
      if (!directory) {
        // System-owned ancestors can allow traversal without allowing ACL
        // inspection. Their permissions stay under operating-system control.
        if (GetLastError() == ERROR_ACCESS_DENIED)
          continue;
        win::fail("The task ancestor could not be checked");
      }
      win::information(directory.get());
      PSECURITY_DESCRIPTOR descriptor = nullptr;
      PSID owner = nullptr;
      const auto status = GetSecurityInfo(
          directory.get(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner,
          nullptr, nullptr, nullptr, &descriptor);
      if (status != ERROR_SUCCESS)
        win::fail("The task ancestor owner is unavailable", status);
      LPWSTR text = nullptr;
      const bool converted = owner && ConvertSidToStringSidW(owner, &text);
      const bool own = converted && win::utf8(text) == win::current_user_sid();
      if (text)
        LocalFree(text);
      LocalFree(descriptor);
      if (own)
        grant(parent, FILE_TRAVERSE | FILE_READ_ATTRIBUTES, false, false, true);
    }
    const auto read = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
    const auto access =
        changing ? read | FILE_GENERIC_WRITE | DELETE | FILE_DELETE_CHILD
                 : read;
    grant(root, access, true, changing);
    TaskFile::visit_entries(root, ".", {}, [&](const TaskFileEntry &entry) {
      if (entry.kind != TaskFileKind::Directory &&
          entry.kind != TaskFileKind::Regular)
        throw std::runtime_error("A Windows runtime scope cannot contain "
                                 "reparse or special entries");
      grant(entry.path, access, entry.kind == TaskFileKind::Directory,
            changing);
      return true;
    });
  }
  void revoke() noexcept {
    try {
      if (resources.empty())
        return;
      win::FileLock permissions(acl_lock);
      for (auto resource = resources.rbegin(); resource != resources.rend();
           ++resource) {
        try {
          win::Handle file(CreateFileW(
              resource->path.c_str(),
              READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES,
              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
              OPEN_EXISTING,
              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
              nullptr));
          if (file && win::identity(file.get()) == resource->identity)
            capability(file.get(), sid, 0, false, true, resource->propagate);
        } catch (...) {
        }
      }
      resources.clear();
    } catch (...) {
    }
  }
};
WindowsSandbox::WindowsSandbox(WindowsSandboxScope scope)
    : impl_(std::make_shared<Impl>(std::move(scope))) {}
ProcessLaunch WindowsSandbox::Admit(const ProcessStartRequest &request) const {
  const auto &scope = impl_->scope;
  const auto working_directory =
      (request.working_directory.is_absolute()
           ? request.working_directory
           : scope.workspace / request.working_directory)
          .lexically_normal();
  if (request.task_id != scope.task_id || !request.executable.is_absolute() ||
      !within(working_directory, scope.workspace))
    throw std::invalid_argument(
        "The process does not belong to this native task scope");
  bool executable_allowed =
      within(request.executable.lexically_normal(), scope.workspace);
  for (const auto &runtime : scope.runtime)
    executable_allowed |=
        within(request.executable.lexically_normal(), runtime.source);
  if (!executable_allowed)
    throw std::runtime_error(
        "The executable needs an explicit task runtime grant");
  auto directory = win::open_directory(working_directory);
  if (!within(std::filesystem::canonical(working_directory), scope.workspace) ||
      !same_path(std::filesystem::canonical(request.executable),
                 request.executable.lexically_normal()))
    throw std::runtime_error(
        "A process path changed or contains a reparse point");
  ProcessLaunch result;
  result.executable = request.executable;
  result.arguments = request.arguments;
  result.working_directory = working_directory;
  result.environment = scope.environment;
  result.mode = request.mode;
  result.rows = request.rows;
  result.columns = request.columns;
  result.runtime_limit = scope.runtime_limit;
  result.resource_access = scope.access;
  result.transport_factory = [owner = impl_](const ProcessLaunch &launch,
                                             ProcessOutputObserver observer) {
    return detail::make_windows_process_transport(launch, std::move(observer),
                                                  owner->sid_text, owner);
  };
  return result;
}
const std::filesystem::path &WindowsSandbox::Workspace() const noexcept {
  return impl_->scope.workspace;
}
const std::string &WindowsSandbox::LauncherVersion() const noexcept {
  return impl_->version;
}
std::string WindowsSandbox::AppContainerSid() const { return impl_->sid_text; }
} // namespace naim::execution
