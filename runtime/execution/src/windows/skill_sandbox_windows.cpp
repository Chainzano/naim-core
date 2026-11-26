#include "naim/execution/skill_sandbox.h"
#if defined(_WIN32)
#include "naim/execution/detail/windows_support.h"
#include "naim/execution/json.h"
#include <aclapi.h>
#include <userenv.h>
#include <algorithm>
#include <cerrno>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// Older SDK headers define these values only for later NTDDI versions. The
// values are fixed by the Windows ABI.
#ifndef PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY
#define PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY                             \
  ProcThreadAttributeValue(14, FALSE, TRUE, FALSE)
#endif
#ifndef PROC_THREAD_ATTRIBUTE_ALL_APPLICATION_PACKAGES_POLICY
#define PROC_THREAD_ATTRIBUTE_ALL_APPLICATION_PACKAGES_POLICY                  \
  ProcThreadAttributeValue(15, FALSE, TRUE, FALSE)
#endif
#ifndef PROCESS_CREATION_CHILD_PROCESS_RESTRICTED
#define PROCESS_CREATION_CHILD_PROCESS_RESTRICTED 0x01
#endif
#ifndef PROCESS_CREATION_ALL_APPLICATION_PACKAGES_OPT_OUT
#define PROCESS_CREATION_ALL_APPLICATION_PACKAGES_OPT_OUT 0x01
#endif

namespace naim::execution {
namespace {
namespace win = detail::windows;

constexpr int kUsageExit = 2;
constexpr int kFaultExit = 125;
constexpr DWORD kReadAccess = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
constexpr DWORD kTempAccess =
    kReadAccess | FILE_GENERIC_WRITE | DELETE | FILE_DELETE_CHILD;
// The wait for one job message before the helper checks the program again.
constexpr DWORD kWatchMs = 500;

class UsageError final : public std::invalid_argument {
public:
  using std::invalid_argument::invalid_argument;
};

struct Options {
  std::wstring profile = L"Maglev.SkillExec";
  unsigned long long memory_mb = 0;
  unsigned long long cpu_ms = 0;
  std::filesystem::path temp;
  std::vector<std::filesystem::path> read_only;
  std::filesystem::path status;
  std::vector<std::wstring> command;
};

unsigned long long positive(const std::wstring &name, const wchar_t *text) {
  wchar_t *end = nullptr;
  errno = 0;
  const auto value = std::wcstoull(text, &end, 10);
  if (errno != 0 || end == text || *end != L'\0' || value == 0 ||
      text[0] == L'-')
    throw UsageError(win::utf8(name) + " needs a positive integer");
  return value;
}

std::filesystem::path folder(const std::wstring &name, const wchar_t *text) {
  const std::filesystem::path path(text);
  const auto attributes = GetFileAttributesW(path.c_str());
  if (!path.is_absolute() || attributes == INVALID_FILE_ATTRIBUTES ||
      !(attributes & FILE_ATTRIBUTE_DIRECTORY))
    throw UsageError(win::utf8(name) +
                     " needs an absolute path of an existing folder");
  return path;
}

Options parse(int argc, wchar_t **argv) {
  Options options;
  int index = 1;
  for (; index < argc; ++index) {
    const std::wstring name(argv[index]);
    if (name == L"--") {
      ++index;
      break;
    }
    if (index + 1 >= argc)
      throw UsageError(win::utf8(name) + " needs a value");
    const wchar_t *value = argv[++index];
    if (name == L"--profile") {
      options.profile = value;
      if (options.profile.empty() || options.profile.size() > 64)
        throw UsageError("--profile needs a name of 1 to 64 characters");
    } else if (name == L"--memory-mb") {
      options.memory_mb = positive(name, value);
    } else if (name == L"--cpu-ms") {
      options.cpu_ms = positive(name, value);
    } else if (name == L"--temp") {
      options.temp = folder(name, value);
    } else if (name == L"--ro") {
      options.read_only.push_back(folder(name, value));
    } else if (name == L"--status") {
      options.status = value;
      if (!options.status.is_absolute())
        throw UsageError("--status needs an absolute path");
    } else {
      throw UsageError("unknown option " + win::utf8(name));
    }
  }
  for (; index < argc; ++index)
    options.command.emplace_back(argv[index]);
  if (options.memory_mb == 0 || options.cpu_ms == 0 || options.temp.empty() ||
      options.status.empty() || options.command.empty())
    throw UsageError("--memory-mb, --cpu-ms, --temp, --status and a program "
                     "after -- are required");
  if (options.memory_mb > (1ULL << 20) || options.cpu_ms > (1ULL << 40))
    throw UsageError("a limit is too large");
  if (!std::filesystem::path(options.command.front()).is_absolute())
    throw UsageError("the program needs an absolute path");
  return options;
}

void write_status(const std::filesystem::path &path, DWORD exit_code,
                  const std::string &limit) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << Json{{"exit", exit_code}, {"limit", limit}}.dump();
  if (!stream)
    throw std::runtime_error("The status file could not be written");
}

// The SID of the AppContainer profile. The profile has no capabilities and
// stays for the next calls.
struct Profile {
  PSID sid = nullptr;
  explicit Profile(const std::wstring &name) {
    const auto created = CreateAppContainerProfile(
        name.c_str(), name.c_str(), L"NAIM skill programs", nullptr, 0, &sid);
    if (created == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
      const auto derived =
          DeriveAppContainerSidFromAppContainerName(name.c_str(), &sid);
      if (FAILED(derived))
        win::fail("The skill AppContainer identity is unavailable",
                  static_cast<DWORD>(derived));
    } else if (FAILED(created)) {
      win::fail("The skill AppContainer could not be created",
                static_cast<DWORD>(created));
    }
  }
  ~Profile() {
    if (sid)
      FreeSid(sid);
  }
  Profile(const Profile &) = delete;
  Profile &operator=(const Profile &) = delete;
};

// Gives the SID an inheritable allow entry on a folder. A folder that has
// the same explicit entry already is not changed, so that a large runtime
// folder is not written again at each call.
void grant(const std::filesystem::path &path, PSID sid, DWORD access) {
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  PACL previous = nullptr;
  const auto queried =
      GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT,
                            DACL_SECURITY_INFORMATION, nullptr, nullptr,
                            &previous, nullptr, &descriptor);
  if (queried != ERROR_SUCCESS)
    win::fail("The folder ACL is unavailable", queried);
  struct Guard {
    HLOCAL value;
    ~Guard() {
      if (value)
        LocalFree(value);
    }
  } descriptor_guard{descriptor};
  if (!previous)
    throw std::runtime_error("A skill folder needs an explicit ACL");
  constexpr BYTE kInherit = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
  for (DWORD index = 0; index < previous->AceCount; ++index) {
    void *raw = nullptr;
    if (!GetAce(previous, index, &raw))
      win::fail("The folder ACL entry is unavailable");
    const auto *header = static_cast<const ACE_HEADER *>(raw);
    if (header->AceType != ACCESS_ALLOWED_ACE_TYPE ||
        (header->AceFlags & (INHERITED_ACE | INHERIT_ONLY_ACE)) ||
        (header->AceFlags & kInherit) != kInherit)
      continue;
    const auto *entry = static_cast<const ACCESS_ALLOWED_ACE *>(raw);
    auto *entry_sid = const_cast<DWORD *>(&entry->SidStart);
    if (EqualSid(entry_sid, sid) && (entry->Mask & access) == access)
      return;
  }
  EXPLICIT_ACCESSW entry{};
  entry.grfAccessPermissions = access;
  entry.grfAccessMode = GRANT_ACCESS;
  entry.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
  entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  entry.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
  entry.Trustee.ptstrName = static_cast<LPWSTR>(sid);
  PACL next = nullptr;
  const auto composed = SetEntriesInAclW(1, &entry, previous, &next);
  if (composed != ERROR_SUCCESS)
    win::fail("The folder ACL could not be composed", composed);
  Guard next_guard{next};
  std::wstring name = path.native();
  const auto changed =
      SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT,
                            DACL_SECURITY_INFORMATION, nullptr, nullptr, next,
                            nullptr);
  if (changed != ERROR_SUCCESS)
    win::fail("The folder access could not be set", changed);
}

void set_job(HANDLE job, JOBOBJECTINFOCLASS kind, void *value, DWORD size) {
  if (!SetInformationJobObject(job, kind, value, size))
    win::fail("The skill job limits could not be set");
}

// One process, the memory and CPU time limits, one core, no desktop access.
void limit_job(HANDLE job, HANDLE port, const Options &options) {
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags =
      JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_JOB_MEMORY |
      JOB_OBJECT_LIMIT_JOB_TIME | JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
      JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
  limits.BasicLimitInformation.ActiveProcessLimit = 1;
  // The time is in units of 100 nanoseconds.
  limits.BasicLimitInformation.PerJobUserTimeLimit.QuadPart =
      static_cast<LONGLONG>(options.cpu_ms) * 10000;
  limits.JobMemoryLimit = static_cast<SIZE_T>(options.memory_mb) * 1024 * 1024;
  set_job(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
  // At the end of the job time the job only posts a message; the helper then
  // stops the job and reports "timeout". The default action would stop the
  // program with ERROR_NOT_ENOUGH_QUOTA (1816) and no message.
  JOBOBJECT_END_OF_JOB_TIME_INFORMATION end_of_time{};
  end_of_time.EndOfJobTimeAction = JOB_OBJECT_POST_AT_END_OF_JOB;
  set_job(job, JobObjectEndOfJobTimeInformation, &end_of_time,
          sizeof(end_of_time));

  JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cpu{};
  cpu.ControlFlags =
      JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
  // The rate is in 1/100 percent of all processors: one core of N.
  const DWORD processors =
      std::max<DWORD>(1, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
  cpu.CpuRate = std::max<DWORD>(1, 10000 / processors);
  set_job(job, JobObjectCpuRateControlInformation, &cpu, sizeof(cpu));

  JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
  ui.UIRestrictionsClass =
      JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
      JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_GLOBALATOMS |
      JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
      JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_WRITECLIPBOARD;
  set_job(job, JobObjectBasicUIRestrictions, &ui, sizeof(ui));

  JOBOBJECT_ASSOCIATE_COMPLETION_PORT association{};
  association.CompletionKey = job;
  association.CompletionPort = port;
  set_job(job, JobObjectAssociateCompletionPortInformation, &association,
          sizeof(association));
}

class Attributes final {
public:
  explicit Attributes(DWORD count) {
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, count, 0, &size);
    storage_.resize(size);
    if (!InitializeProcThreadAttributeList(get(), count, 0, &size))
      win::fail("The skill process attributes could not be created");
    initialized_ = true;
  }
  ~Attributes() {
    if (initialized_)
      DeleteProcThreadAttributeList(get());
  }
  Attributes(const Attributes &) = delete;
  Attributes &operator=(const Attributes &) = delete;
  LPPROC_THREAD_ATTRIBUTE_LIST get() {
    return reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
  }
  void set(DWORD_PTR key, void *value, SIZE_T size) {
    if (!UpdateProcThreadAttribute(get(), 0, key, value, size, nullptr,
                                   nullptr))
      win::fail("A skill process attribute could not be set");
  }

private:
  std::vector<unsigned char> storage_;
  bool initialized_ = false;
};

// The environment of the helper with TEMP and TMP set to the call folder,
// sorted by name without case as Windows needs.
std::vector<wchar_t> environment(const std::filesystem::path &temp) {
  struct Less {
    bool operator()(const std::wstring &a, const std::wstring &b) const {
      return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) ==
             CSTR_LESS_THAN;
    }
  };
  std::map<std::wstring, std::wstring, Less> entries;
  wchar_t *block = GetEnvironmentStringsW();
  if (!block)
    win::fail("The helper environment is unavailable");
  for (const wchar_t *item = block; *item; item += std::wcslen(item) + 1) {
    const std::wstring text(item);
    // A name can start with '=' (the current folder of a drive).
    const auto equal = text.find(L'=', 1);
    if (equal == std::wstring::npos)
      continue;
    entries[text.substr(0, equal)] = text.substr(equal + 1);
  }
  FreeEnvironmentStringsW(block);
  entries[L"TEMP"] = temp.native();
  entries[L"TMP"] = temp.native();
  std::vector<wchar_t> result;
  for (const auto &[name, value] : entries) {
    const auto entry = name + L"=" + value;
    result.insert(result.end(), entry.begin(), entry.end());
    result.push_back(L'\0');
  }
  result.push_back(L'\0');
  return result;
}

HANDLE inheritable_standard_handle(DWORD which) {
  const HANDLE handle = GetStdHandle(which);
  if (handle == nullptr || handle == INVALID_HANDLE_VALUE)
    throw std::runtime_error("The helper needs stdin, stdout and stderr");
  if (!SetHandleInformation(handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
    win::fail("A standard handle could not be made inheritable");
  return handle;
}

// Reads the job messages until the last process of the job ended. Returns
// the limit that the job hit. At the end of the job time it stops the job.
std::string watch(HANDLE job, HANDLE port, HANDLE child) {
  std::string limit;
  while (true) {
    DWORD message = 0;
    ULONG_PTR key = 0;
    LPOVERLAPPED overlapped = nullptr;
    if (!GetQueuedCompletionStatus(port, &message, &key, &overlapped,
                                   kWatchMs)) {
      // No message in this time: stop when the program has ended.
      if (WaitForSingleObject(child, 0) == WAIT_OBJECT_0)
        return limit;
      continue;
    }
    switch (message) {
    case JOB_OBJECT_MSG_JOB_MEMORY_LIMIT:
    case JOB_OBJECT_MSG_PROCESS_MEMORY_LIMIT:
      limit = "memory_limit";
      break;
    case JOB_OBJECT_MSG_END_OF_JOB_TIME:
    case JOB_OBJECT_MSG_END_OF_PROCESS_TIME:
      if (limit.empty())
        limit = "timeout";
      TerminateJobObject(job, kFaultExit);
      break;
    case JOB_OBJECT_MSG_ACTIVE_PROCESS_ZERO:
      return limit;
    default:
      break;
    }
  }
}

DWORD run(const Options &options) {
  const Profile profile(options.profile);
  for (const auto &path : options.read_only)
    grant(path, profile.sid, kReadAccess);
  grant(options.temp, profile.sid, kTempAccess);

  win::Handle job(CreateJobObjectW(nullptr, nullptr));
  if (!job)
    win::fail("The skill job could not be created");
  win::Handle port(CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1));
  if (!port)
    win::fail("The skill job port could not be created");
  limit_job(job.get(), port.get(), options);

  // Three separate handles: the protocol needs stderr apart from stdout.
  std::vector<HANDLE> handles{inheritable_standard_handle(STD_INPUT_HANDLE),
                              inheritable_standard_handle(STD_OUTPUT_HANDLE),
                              inheritable_standard_handle(STD_ERROR_HANDLE)};
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = handles[0];
  startup.StartupInfo.hStdOutput = handles[1];
  startup.StartupInfo.hStdError = handles[2];
  std::sort(handles.begin(), handles.end());
  handles.erase(std::unique(handles.begin(), handles.end()), handles.end());

  Attributes attributes(4);
  SECURITY_CAPABILITIES capabilities{};
  capabilities.AppContainerSid = profile.sid;
  capabilities.Capabilities = nullptr;
  capabilities.CapabilityCount = 0;
  attributes.set(PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &capabilities,
                 sizeof(capabilities));
  DWORD packages = PROCESS_CREATION_ALL_APPLICATION_PACKAGES_OPT_OUT;
  attributes.set(PROC_THREAD_ATTRIBUTE_ALL_APPLICATION_PACKAGES_POLICY,
                 &packages, sizeof(packages));
  DWORD children = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
  attributes.set(PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY, &children,
                 sizeof(children));
  attributes.set(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(),
                 handles.size() * sizeof(HANDLE));
  startup.lpAttributeList = attributes.get();

  std::wstring command = win::quote_argument(options.command.front());
  for (std::size_t index = 1; index < options.command.size(); ++index)
    command += L" " + win::quote_argument(options.command[index]);
  auto block = environment(options.temp);
  PROCESS_INFORMATION process{};
  const DWORD flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT |
                      EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW;
  if (!CreateProcessW(options.command.front().c_str(), command.data(), nullptr,
                      nullptr, TRUE, flags, block.data(),
                      options.temp.c_str(), &startup.StartupInfo, &process))
    win::fail("The skill program could not be started");
  win::Handle child(process.hProcess);
  win::Handle thread(process.hThread);
  if (!AssignProcessToJobObject(job.get(), child.get())) {
    const auto error = GetLastError();
    TerminateProcess(child.get(), kFaultExit);
    win::fail("The skill program could not enter its job", error);
  }
  if (ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
    const auto error = GetLastError();
    TerminateJobObject(job.get(), kFaultExit);
    win::fail("The skill program could not be resumed", error);
  }
  thread.reset();
  const auto limit = watch(job.get(), port.get(), child.get());
  if (WaitForSingleObject(child.get(), INFINITE) != WAIT_OBJECT_0)
    win::fail("The skill program could not be watched");
  DWORD exit_code = 0;
  if (!GetExitCodeProcess(child.get(), &exit_code))
    win::fail("The skill program exit code is unavailable");
  write_status(options.status, exit_code, limit);
  return exit_code;
}
} // namespace

int RunSkillSandbox(int argc, wchar_t **argv) {
  std::optional<std::filesystem::path> status;
  try {
    const auto options = parse(argc, argv);
    status = options.status;
    return static_cast<int>(run(options));
  } catch (const UsageError &error) {
    std::cerr << "naim-skill-sandbox: " << error.what() << "\n";
    return kUsageExit;
  } catch (const std::exception &error) {
    std::cerr << "naim-skill-sandbox: " << error.what() << "\n";
  }
  if (status) {
    try {
      write_status(*status, kFaultExit, "");
    } catch (const std::exception &error) {
      std::cerr << "naim-skill-sandbox: " << error.what() << "\n";
    }
  }
  return kFaultExit;
}
} // namespace naim::execution
#endif
