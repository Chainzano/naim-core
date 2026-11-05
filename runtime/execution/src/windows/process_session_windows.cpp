#include "naim/execution/detail/windows_process.h"
#include "naim/execution/detail/windows_support.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <mutex>
#include <sddl.h>
#include <thread>

namespace naim::execution {
namespace {
namespace win = detail::windows;
using namespace std::chrono_literals;
class Attributes final {
public:
  explicit Attributes(DWORD count) {
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, count, 0, &size);
    storage_.resize(size);
    if (!InitializeProcThreadAttributeList(get(), count, 0, &size))
      win::fail("Process attributes could not be created");
    initialized_ = true;
  }
  ~Attributes() {
    if (initialized_)
      DeleteProcThreadAttributeList(get());
  }
  LPPROC_THREAD_ATTRIBUTE_LIST get() {
    return reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
  }
  void set(DWORD_PTR key, void *value, SIZE_T size) {
    if (!UpdateProcThreadAttribute(get(), 0, key, value, size, nullptr,
                                   nullptr))
      win::fail("Process attribute could not be set");
  }

private:
  std::vector<unsigned char> storage_;
  bool initialized_ = false;
};
struct Pipe {
  win::Handle parent, child;
  static Pipe create(bool input) {
    const auto name = L"\\\\.\\pipe\\naim-process-" + win::wide(win::nonce());
    win::PrivateSecurity security;
    Pipe result;
    result.parent.reset(CreateNamedPipeW(
        name.c_str(),
        (input ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) |
            FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
            PIPE_REJECT_REMOTE_CLIENTS,
        1, 65536, 65536, 0, security.attributes()));
    if (!result.parent)
      win::fail("Process pipe could not be created");
    auto attributes = *security.attributes();
    attributes.bInheritHandle = TRUE;
    result.child.reset(CreateFileW(
        name.c_str(), input ? GENERIC_READ : GENERIC_WRITE, 0, &attributes,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!result.child)
      win::fail("Process pipe child could not be created");
    OVERLAPPED operation{};
    win::Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event)
      win::fail("Process pipe event could not be created");
    operation.hEvent = event.get();
    if (!ConnectNamedPipe(result.parent.get(), &operation) &&
        GetLastError() != ERROR_PIPE_CONNECTED)
      win::fail("Process pipe could not be connected");
    return result;
  }
};
void validate(const ProcessLaunch &launch) {
  if (!launch.executable.is_absolute() ||
      !launch.working_directory.is_absolute() ||
      !launch.output_path.is_absolute() || !launch.rows || !launch.columns ||
      launch.rows > SHRT_MAX || launch.columns > SHRT_MAX ||
      launch.runtime_limit.count() < 0 ||
      (launch.mode != ProcessMode::Pipe &&
       launch.mode != ProcessMode::Terminal))
    throw std::invalid_argument(
        "Process launch requires absolute paths, a valid mode and dimensions");
  for (const auto &path :
       {launch.executable, launch.working_directory, launch.output_path})
    if (path.native().find(L'\0') != std::wstring::npos)
      throw std::invalid_argument("Process path contains a null character");
  for (const auto &value : launch.arguments)
    if (value.find('\0') != std::string::npos)
      throw std::invalid_argument("Process argument contains a null character");
  for (const auto &[name, value] : launch.environment)
    if (name.empty() || name.find_first_of("=\0", 0, 2) != std::string::npos ||
        value.find('\0') != std::string::npos)
      throw std::invalid_argument("Invalid process environment entry");
}
std::filesystem::path checked_output(const ProcessLaunch &launch) {
  validate(launch);
  return launch.output_path;
}
class WindowsProcessTransport final : public ProcessTransport {
public:
  WindowsProcessTransport(const ProcessLaunch &launch,
                          ProcessOutputObserver observer,
                          const std::string &app_container_sid,
                          std::shared_ptr<void> lifetime)
      : lifetime_(std::move(lifetime)),
        log_(checked_output(launch), launch.output_capacity),
        mode_(launch.mode), runtime_limit_(launch.runtime_limit),
        observer_(std::move(observer)) {
    auto input = Pipe::create(true), output = Pipe::create(false);
    input_ = std::move(input.parent);
    output_ = std::move(output.parent);
    job_.reset(CreateJobObjectW(nullptr, nullptr));
    if (!job_)
      win::fail("Process job could not be created");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job_.get(), JobObjectExtendedLimitInformation,
                                 &limits, sizeof(limits)))
      win::fail("Process job limits could not be set");
    Attributes attributes(app_container_sid.empty() ? 1 : 2);
    HPCON console = nullptr;
    struct ConsoleGuard {
      HPCON &value;
      ~ConsoleGuard() {
        if (value)
          ClosePseudoConsole(value);
      }
    } console_guard{console};
    std::array<HANDLE, 2> inherited{input.child.get(), output.child.get()};
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    // Null standard handles select the new console's handles. Without this
    // flag Windows can keep a redirected parent's stdin/stdout in a ConPTY.
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.lpAttributeList = attributes.get();
    if (mode_ == ProcessMode::Terminal) {
      const auto status = CreatePseudoConsole(
          {static_cast<SHORT>(launch.columns), static_cast<SHORT>(launch.rows)},
          input.child.get(), output.child.get(), 0, &console);
      if (FAILED(status))
        win::fail("Process terminal could not be created",
                  static_cast<DWORD>(status));
      attributes.set(PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console,
                     sizeof(console));
    } else {
      startup.StartupInfo.hStdInput = input.child.get();
      startup.StartupInfo.hStdOutput = output.child.get();
      startup.StartupInfo.hStdError = output.child.get();
      attributes.set(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
                     sizeof(inherited));
    }
    PSID raw_sid = nullptr;
    struct SidGuard {
      PSID &value;
      ~SidGuard() {
        if (value)
          LocalFree(value);
      }
    } sid_guard{raw_sid};
    SECURITY_CAPABILITIES capabilities{};
    if (!app_container_sid.empty()) {
      const auto text = win::wide(app_container_sid);
      if (!ConvertStringSidToSidW(text.c_str(), &raw_sid))
        win::fail("Task AppContainer identity is invalid");
      capabilities.AppContainerSid = raw_sid;
      attributes.set(PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &capabilities,
                     sizeof(capabilities));
    }
    std::wstring command = win::quote_argument(launch.executable.native());
    for (const auto &argument : launch.arguments)
      command += L" " + win::quote_argument(win::wide(argument));
    std::vector<wchar_t> environment;
    // Windows environment blocks use case-insensitive sorted names.
    struct Less {
      bool operator()(const std::wstring &a, const std::wstring &b) const {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) ==
               CSTR_LESS_THAN;
      }
    };
    std::map<std::wstring, std::wstring, Less> entries;
    for (const auto &[name, value] : launch.environment) {
      if (!entries.emplace(win::wide(name), win::wide(value)).second)
        throw std::invalid_argument("Duplicate Windows environment name");
    }
    for (const auto &[name, value] : entries) {
      const auto entry = name + L"=" + value;
      environment.insert(environment.end(), entry.begin(), entry.end());
      environment.push_back(L'\0');
    }
    environment.push_back(L'\0');
    if (entries.empty())
      environment.push_back(L'\0');
    PROCESS_INFORMATION process{};
    const auto flags = CREATE_UNICODE_ENVIRONMENT |
                       EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED |
                       (mode_ == ProcessMode::Pipe ? CREATE_NO_WINDOW : 0);
    if (!CreateProcessW(launch.executable.c_str(), command.data(), nullptr,
                        nullptr, mode_ == ProcessMode::Pipe, flags,
                        environment.data(), launch.working_directory.c_str(),
                        &startup.StartupInfo, &process))
      win::fail("The admitted process could not be started");
    process_.reset(process.hProcess);
    win::Handle thread(process.hThread);
    if (!AssignProcessToJobObject(job_.get(), process_.get())) {
      const auto error = GetLastError();
      TerminateProcess(process_.get(), 1);
      win::fail("The process could not enter its job", error);
    }
    if (ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
      TerminateJobObject(job_.get(), 1);
      win::fail("The admitted process could not be resumed");
    }
    input.child.reset();
    output.child.reset();
    console_ = std::exchange(console, nullptr);
    started_ = std::chrono::steady_clock::now();
    try {
      collector_ =
          std::jthread([this](std::stop_token stop) { collect(stop); });
      monitor_ = std::jthread([this](std::stop_token stop) { monitor(stop); });
    } catch (...) {
      TerminateJobObject(job_.get(), 1);
      if (console_) {
        ClosePseudoConsole(console_);
        console_ = nullptr;
      }
      if (collector_.joinable()) {
        collector_.request_stop();
        CancelIoEx(output_.get(), nullptr);
        collector_.join();
      }
      throw;
    }
  }
  ~WindowsProcessTransport() override {
    TerminateJobObject(job_.get(), 1);
    CloseInput();
    monitor_.request_stop();
    if (monitor_.joinable())
      monitor_.join();
    collector_.request_stop();
    CancelIoEx(output_.get(), nullptr);
    if (collector_.joinable())
      collector_.join();
  }
  ProcessState State() const override {
    std::lock_guard lock(state_mutex_);
    auto result = state_;
    if (WaitForSingleObject(process_.get(), 0) == WAIT_OBJECT_0) {
      DWORD code = 0;
      if (!GetExitCodeProcess(process_.get(), &code))
        win::fail("Process exit state is unavailable");
      result.exited = true;
      result.exit_code = static_cast<int>(code);
    }
    return result;
  }
  ProcessState Wait(std::chrono::milliseconds timeout) override {
    if (timeout.count() < 0)
      throw std::invalid_argument("A process wait must be bounded");
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
      auto state = State();
      if (state.exited && state.output_closed)
        return state;
      if (std::chrono::steady_clock::now() >= deadline)
        return state;
      std::this_thread::sleep_for(2ms);
    } while (true);
  }
  ProcessOutputSlice Read(std::uint64_t offset, std::size_t count) override {
    return log_.Read(offset, count);
  }
  std::size_t Write(std::string_view bytes,
                    std::chrono::milliseconds timeout) override {
    if (timeout.count() < 0)
      throw std::invalid_argument("A process input wait must be bounded");
    std::lock_guard lock(input_mutex_);
    if (!input_)
      throw std::runtime_error("Process input is closed");
    if (bytes.empty())
      return 0;
    win::Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event)
      win::fail("Process input event is unavailable");
    OVERLAPPED operation{};
    operation.hEvent = event.get();
    DWORD written = 0;
    const auto count =
        static_cast<DWORD>(std::min<std::size_t>(bytes.size(), 65536));
    if (WriteFile(input_.get(), bytes.data(), count, &written, &operation))
      return written;
    if (GetLastError() != ERROR_IO_PENDING)
      win::fail("Process input failed");
    const auto wait = WaitForSingleObject(
        event.get(), static_cast<DWORD>(std::min<std::int64_t>(timeout.count(),
                                                               MAXDWORD - 1)));
    if (wait != WAIT_OBJECT_0)
      CancelIoEx(input_.get(), &operation);
    if (!GetOverlappedResult(input_.get(), &operation, &written, TRUE)) {
      if (GetLastError() == ERROR_OPERATION_ABORTED && wait == WAIT_TIMEOUT)
        return written;
      win::fail("Process input completion failed");
    }
    return written;
  }
  void CloseInput() override {
    std::lock_guard lock(input_mutex_);
    input_.reset();
    std::lock_guard state_lock(state_mutex_);
    state_.input_closed = true;
  }
  void Resize(unsigned short rows, unsigned short columns) override {
    if (mode_ != ProcessMode::Terminal || !rows || !columns ||
        rows > SHRT_MAX || columns > SHRT_MAX)
      throw std::invalid_argument("Invalid process terminal size");
    std::lock_guard lock(console_mutex_);
    if (!console_)
      throw std::runtime_error("The process terminal is closed");
    const auto status = ResizePseudoConsole(
        console_, {static_cast<SHORT>(columns), static_cast<SHORT>(rows)});
    if (FAILED(status))
      win::fail("The process terminal could not be resized",
                static_cast<DWORD>(status));
  }
  void Terminate() override {
    if (!TerminateJobObject(job_.get(), 1))
      win::fail("The process job could not be stopped");
  }

private:
  void monitor(std::stop_token stop) noexcept {
    while (!stop.stop_requested()) {
      if (runtime_limit_.count() &&
          std::chrono::steady_clock::now() - started_ >= runtime_limit_) {
        TerminateJobObject(job_.get(), 1);
        std::lock_guard lock(state_mutex_);
        state_.runtime_expired = true;
      }
      JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
      if (QueryInformationJobObject(job_.get(),
                                    JobObjectBasicAccountingInformation,
                                    &accounting, sizeof(accounting), nullptr) &&
          !accounting.ActiveProcesses)
        break;
      std::this_thread::sleep_for(10ms);
    }
    // ConPTY close can wait for output. The collector stays active here.
    std::lock_guard lock(console_mutex_);
    if (console_) {
      ClosePseudoConsole(console_);
      console_ = nullptr;
    }
  }
  void collect(std::stop_token stop) noexcept {
    try {
      win::Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
      if (!event)
        win::fail("Process output event is unavailable");
      std::array<char, 65536> bytes{};
      while (!stop.stop_requested()) {
        ResetEvent(event.get());
        OVERLAPPED operation{};
        operation.hEvent = event.get();
        DWORD count = 0;
        if (!ReadFile(output_.get(), bytes.data(),
                      static_cast<DWORD>(bytes.size()), &count, &operation)) {
          const auto error = GetLastError();
          if (error == ERROR_BROKEN_PIPE)
            break;
          if (error != ERROR_IO_PENDING)
            win::fail("Process output read failed", error);
          while (WaitForSingleObject(event.get(), 20) == WAIT_TIMEOUT &&
                 !stop.stop_requested()) {
          }
          if (stop.stop_requested())
            CancelIoEx(output_.get(), &operation);
          if (!GetOverlappedResult(output_.get(), &operation, &count, TRUE)) {
            const auto completion = GetLastError();
            if (completion == ERROR_BROKEN_PIPE ||
                (completion == ERROR_OPERATION_ABORTED &&
                 stop.stop_requested()))
              break;
            win::fail("Process output completion failed", completion);
          }
        }
        if (!count)
          break;
        if (observer_) {
          try {
            const auto response =
                observer_(std::string_view(bytes.data(), count));
            if (!response.empty())
              Write(response, 20ms);
          } catch (const std::exception &error) {
            std::lock_guard lock(state_mutex_);
            state_.observer_error = error.what();
            observer_ = {};
          }
        }
        try {
          log_.Append(std::string_view(bytes.data(), count));
        } catch (const std::exception &error) {
          std::lock_guard lock(state_mutex_);
          state_.output_error = error.what();
        }
      }
    } catch (const std::exception &error) {
      std::lock_guard lock(state_mutex_);
      state_.output_error = error.what();
    }
    std::lock_guard lock(state_mutex_);
    state_.output_closed = true;
  }
  std::shared_ptr<void> lifetime_;
  ProcessOutputLog log_;
  ProcessMode mode_;
  std::chrono::milliseconds runtime_limit_;
  ProcessOutputObserver observer_;
  win::Handle process_, job_, input_, output_;
  HPCON console_ = nullptr;
  mutable std::mutex state_mutex_;
  std::mutex input_mutex_, console_mutex_;
  ProcessState state_;
  std::chrono::steady_clock::time_point started_;
  std::jthread collector_, monitor_;
};
} // namespace
std::unique_ptr<ProcessTransport>
detail::make_native_process_transport(const ProcessLaunch &launch,
                                      ProcessOutputObserver observer) {
  return make_windows_process_transport(launch, std::move(observer), {});
}
std::unique_ptr<ProcessTransport> detail::make_windows_process_transport(
    const ProcessLaunch &launch, ProcessOutputObserver observer,
    const std::string &app_container_sid, std::shared_ptr<void> lifetime) {
  return std::make_unique<WindowsProcessTransport>(
      launch, std::move(observer), app_container_sid, std::move(lifetime));
}
} // namespace naim::execution
