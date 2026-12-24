#include "naim/execution/detail/process_transport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <sys/ioctl.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include "../linux/hands_cgroup.h"
#include <sys/mman.h>
#include <sys/resource.h>
#endif
#include <sys/socket.h>
#include <sys/wait.h>
#include <system_error>
#include <termios.h>
#include <thread>
#include <unistd.h>
#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif

namespace naim::execution {
namespace {
#if defined(__linux__) && !defined(__ANDROID__)
// Called after fork in the launcher child. Never raise a stricter host limit.
bool apply_sandbox_limits() noexcept {
  const auto cap = [](int resource, rlim_t maximum) {
    rlimit limit{};
    if (::getrlimit(resource, &limit) != 0)
      return false;
    limit.rlim_cur = std::min(limit.rlim_cur, maximum);
    limit.rlim_max = limit.rlim_cur;
    return ::setrlimit(resource, &limit) == 0;
  };
  constexpr rlim_t gib = 1024UL * 1024 * 1024;
  // Linux counts threads for the real UID, including other active sessions.
  return cap(RLIMIT_CORE, 0) && cap(RLIMIT_NOFILE, 4096) &&
         cap(RLIMIT_NPROC, 1024) && cap(RLIMIT_FSIZE, gib) &&
         cap(RLIMIT_DATA, 2 * gib) && cap(RLIMIT_CPU, 3600);
}
#endif

class FileDescriptor final {
public:
  explicit FileDescriptor(int fd = -1) : fd_(fd) {}
  ~FileDescriptor() { Reset(); }
  FileDescriptor(const FileDescriptor &) = delete;
  FileDescriptor &operator=(const FileDescriptor &) = delete;
  int Get() const { return fd_; }
  void Reset(int fd = -1) {
    if (fd_ >= 0)
      ::close(fd_);
    fd_ = fd;
  }

private:
  int fd_;
};

[[noreturn]] void system_error(const char *operation) {
  throw std::system_error(errno, std::generic_category(), operation);
}

void configure_fd(FileDescriptor &descriptor, bool nonblocking) {
  if (descriptor.Get() < 3) {
    const int replacement = ::fcntl(descriptor.Get(), F_DUPFD_CLOEXEC, 3);
    if (replacement < 0)
      system_error("Move process descriptor above standard I/O");
    descriptor.Reset(replacement);
  }
  const int fd = descriptor.Get();
  if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
      (nonblocking && ::fcntl(fd, F_SETFL, O_NONBLOCK) < 0))
    system_error("Configure process descriptor");
}

#if defined(__linux__) && !defined(__ANDROID__)
#include "../linux/sandbox_filter.inc"

void prepare_filter(FileDescriptor &descriptor) {
  if (sandbox_filter.empty())
    throw std::runtime_error("Unsupported Linux Hands filter architecture");
  descriptor.Reset(::memfd_create("naim-hands-filter", MFD_CLOEXEC));
  if (descriptor.Get() < 0)
    system_error("Create Linux Hands filter");
  configure_fd(descriptor, false);
  const auto count = ::write(descriptor.Get(), sandbox_filter.data(),
                             sandbox_filter.size());
  if (count < 0 || ::lseek(descriptor.Get(), 0, SEEK_SET) < 0)
    system_error("Prepare Linux Hands filter");
  if (static_cast<std::size_t>(count) != sandbox_filter.size())
    throw std::runtime_error("Incomplete Linux Hands filter");
}
#endif

void validate(const ProcessLaunch &launch) {
  if ((launch.mode != ProcessMode::Pipe &&
       launch.mode != ProcessMode::Terminal) ||
      (launch.resource_access != ProcessResourceAccess::Observe &&
       launch.resource_access != ProcessResourceAccess::Change))
    throw std::invalid_argument("Invalid process mode or resource access");
  if (!launch.executable.is_absolute() ||
      !launch.working_directory.is_absolute() ||
      !launch.output_path.is_absolute() || launch.rows == 0 ||
      launch.columns == 0 || launch.runtime_limit.count() < 0)
    throw std::invalid_argument(
        "Process requires absolute paths and nonzero dimensions");
  const auto no_null = [](const std::string &value) {
    if (value.find('\0') != std::string::npos)
      throw std::invalid_argument("Process argument contains a null byte");
  };
  no_null(launch.executable.string());
  no_null(launch.working_directory.string());
  no_null(launch.output_path.string());
  for (const auto &value : launch.arguments)
    no_null(value);
  for (const auto &[name, value] : launch.environment) {
    if (name.empty() || name.find('=') != std::string::npos)
      throw std::invalid_argument("Invalid process environment name");
    no_null(name);
    no_null(value);
  }
}
} // namespace

class PosixProcessTransport final : public ProcessTransport {
public:
  PosixProcessTransport(const ProcessLaunch &launch,
                        ProcessOutputObserver observer)
      : log_(launch.output_path, launch.output_capacity), mode_(launch.mode),
        runtime_limit_(launch.runtime_limit), observer_(std::move(observer)) {
    // Prepare every allocation before fork. The child uses only native setup
    // calls and execve, with an explicit environment and no shell
    // interpolation.
    const auto executable = launch.executable.string();
    const auto directory = launch.working_directory.string();
    std::vector<std::string> args{executable};
    FileDescriptor filter;
#if defined(__linux__) && !defined(__ANDROID__)
    auto cgroup = launch.linux_cgroup.empty()
        ? detail::TaskFileDescriptor()
        : detail::OpenHandsCgroup(launch.linux_cgroup);
    if (launch.linux_sandbox) {
      prepare_filter(filter);
      args.insert(args.end(), {"--seccomp", std::to_string(filter.Get())});
    }
#else
    if (launch.linux_sandbox || !launch.linux_cgroup.empty())
      throw std::runtime_error("Linux Hands is unavailable on this platform");
#endif
    args.insert(args.end(), launch.arguments.begin(), launch.arguments.end());
    std::vector<char *> argv;
    for (auto &arg : args)
      argv.push_back(arg.data());
    argv.push_back(nullptr);
    std::vector<std::string> environment;
    for (const auto &[name, value] : launch.environment)
      environment.push_back(name + "=" + value);
    std::vector<char *> envp;
    for (auto &entry : environment)
      envp.push_back(entry.data());
    envp.push_back(nullptr);
    const auto max_fd = ::sysconf(_SC_OPEN_MAX);
    if (max_fd < 0)
      system_error("Read process descriptor limit");

    int pair[2];
    if (::pipe(pair) < 0)
      system_error("Create process launch pipe");
    FileDescriptor error_read(pair[0]), error_write(pair[1]);
    configure_fd(error_read, false);
    configure_fd(error_write, false);

    FileDescriptor child_input, child_output;
    if (mode_ == ProcessMode::Terminal) {
      winsize size{launch.rows, launch.columns, 0, 0};
      int master, slave;
      if (::openpty(&master, &slave, nullptr, nullptr, &size) < 0)
        system_error("Open process terminal");
      output_.Reset(master);
      child_output.Reset(slave);
#ifdef IUTF8
      termios attributes{};
      if (::tcgetattr(slave, &attributes) < 0)
        system_error("Read terminal input mode");
      attributes.c_iflag |= IUTF8;
      if (::tcsetattr(slave, TCSANOW, &attributes) < 0)
        system_error("Configure Unicode terminal input");
#endif
      configure_fd(output_, true);
      configure_fd(child_output, false);
    } else {
      if (::pipe(pair) < 0)
        system_error("Create process output pipe");
      output_.Reset(pair[0]);
      child_output.Reset(pair[1]);
      configure_fd(output_, true);
      configure_fd(child_output, false);
      if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0)
        system_error("Create process input channel");
      input_.Reset(pair[0]);
      child_input.Reset(pair[1]);
      configure_fd(input_, true);
      configure_fd(child_input, false);
#if defined(__APPLE__)
      const int enabled = 1;
      if (::setsockopt(input_.Get(), SOL_SOCKET, SO_NOSIGPIPE, &enabled,
                       sizeof(enabled)) < 0)
        system_error("Configure process input signal handling");
#endif
    }

    pid_ = ::fork();
    if (pid_ < 0)
      system_error("Create process");
    if (pid_ == 0) {
      const auto fail = [&](int error) {
        ssize_t ignored;
        do {
          ignored = ::write(error_write.Get(), &error, sizeof(error));
        } while (ignored < 0 && errno == EINTR);
        (void)ignored;
        ::_exit(127);
      };
      struct sigaction default_signal{};
      default_signal.sa_handler = SIG_DFL;
      sigemptyset(&default_signal.sa_mask);
      for (int signal = 1; signal < NSIG; ++signal)
        ::sigaction(signal, &default_signal, nullptr);
      sigset_t empty_mask;
      sigemptyset(&empty_mask);
      if (::sigprocmask(SIG_SETMASK, &empty_mask, nullptr) < 0)
        fail(errno);
      if (mode_ == ProcessMode::Terminal) {
        if (::setsid() < 0 || ::ioctl(child_output.Get(), TIOCSCTTY, 0) < 0)
          fail(errno);
      } else if (::setsid() < 0) {
        // A new session without a controlling terminal: the process group
        // is this PID, and no descendant can inject input into a terminal.
        fail(errno);
      }
      const auto in = mode_ == ProcessMode::Terminal ? child_output.Get()
                                                     : child_input.Get();
      if (::dup2(in, STDIN_FILENO) < 0 ||
          ::dup2(child_output.Get(), STDOUT_FILENO) < 0 ||
          ::dup2(child_output.Get(), STDERR_FILENO) < 0 ||
          ::chdir(directory.c_str()) < 0)
        fail(errno);
#if defined(__linux__) && !defined(__ANDROID__)
      if (cgroup.value >= 0) {
        // PID 0 moves the calling child before any untrusted code can run.
        ssize_t written;
        do {
          written = ::write(cgroup.value, "0", 1);
        } while (written < 0 && errno == EINTR);
        if (written != 1)
          fail(-(written < 0 ? errno : EIO));
      }
#endif
      // Never inherit unrelated application sockets or files.
      for (int fd = 3; fd < max_fd; ++fd)
        if (fd != error_write.Get() && fd != filter.Get())
          ::close(fd);
#if defined(__linux__) && !defined(__ANDROID__)
      // Only bubblewrap inherits the filter. It loads it after mount setup.
      if (launch.linux_sandbox &&
          (::fcntl(filter.Get(), F_SETFD, 0) < 0 || !apply_sandbox_limits()))
        fail(errno);
#endif
      ::execve(executable.c_str(), argv.data(), envp.data());
      fail(errno);
    }
    child_input.Reset();
    child_output.Reset();
    error_write.Reset();
    int launch_error = 0;
    ssize_t count;
    do {
      count = ::read(error_read.Get(), &launch_error, sizeof(launch_error));
    } while (count < 0 && errno == EINTR);
    if (count != 0) {
      const int error = count > 0 ? launch_error : errno;
      ::kill(pid_, SIGKILL);
      while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {
      }
      if (error < 0)
        throw std::system_error(-error, std::generic_category(),
                                "Join the delegated Hands cgroup");
      throw std::system_error(error, std::generic_category(), "Launch process");
    }
    try {
      reader_ = std::thread([this] { Collect(); });
    } catch (...) {
      ::kill(-pid_, SIGKILL);
      while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {
      }
      throw;
    }
  }

  ~PosixProcessTransport() override {
    {
      std::lock_guard lock(mutex_);
      if (!reaped_)
        ::kill(-pid_, SIGKILL);
    }
    stopping_ = true;
    if (reader_.joinable())
      reader_.join();
  }

  ProcessState State() const override {
    std::lock_guard lock(mutex_);
    return state_;
  }

  ProcessState Wait(std::chrono::milliseconds timeout) override {
    if (timeout.count() < 0)
      throw std::invalid_argument("Negative process wait timeout");
    std::unique_lock lock(mutex_);
    changed_.wait_for(lock, timeout,
                      [&] { return state_.exited && state_.output_closed; });
    return state_;
  }

  std::size_t Write(std::string_view bytes,
                    std::chrono::milliseconds timeout) override {
    if (timeout.count() < 0)
      throw std::invalid_argument("Negative process input timeout");
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock input_lock(input_mutex_, std::defer_lock);
    if (!input_lock.try_lock() && !input_lock.try_lock_until(deadline))
      return 0;
    {
      std::lock_guard lock(mutex_);
      if (state_.exited || state_.input_closed)
        throw std::runtime_error("Process input is closed");
    }
    const int fd =
        mode_ == ProcessMode::Terminal ? output_.Get() : input_.Get();
    std::size_t written = 0;
    while (written < bytes.size()) {
      const auto count = WriteBytes(fd, bytes.substr(written));
      if (count > 0) {
        written += static_cast<std::size_t>(count);
        continue;
      }
      if (count < 0 && errno == EINTR)
        continue;
      if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
        system_error("Write process input");
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now());
      if (remaining.count() <= 0)
        break;
      pollfd descriptor{fd, POLLOUT, 0};
      ::poll(&descriptor, 1,
             static_cast<int>(std::min<std::int64_t>(remaining.count(), 50)));
    }
    return written;
  }

  void CloseInput() override {
    if (mode_ == ProcessMode::Terminal)
      throw std::logic_error("Use terminal input to send EOF in terminal mode");
    std::lock_guard input_lock(input_mutex_);
    if (::shutdown(input_.Get(), SHUT_WR) < 0 && errno != ENOTCONN)
      system_error("Close process input");
    std::lock_guard lock(mutex_);
    state_.input_closed = true;
  }

  void Resize(unsigned short rows, unsigned short columns) override {
    if (mode_ != ProcessMode::Terminal || rows == 0 || columns == 0)
      throw std::invalid_argument("Terminal resize needs nonzero dimensions");
    const winsize size{rows, columns, 0, 0};
    if (::ioctl(output_.Get(), TIOCSWINSZ, &size) < 0)
      system_error("Resize process terminal");
  }

  void Terminate() override {
    std::lock_guard lock(mutex_);
    if (!reaped_ && ::kill(-pid_, SIGKILL) < 0 && errno != ESRCH)
      system_error("Terminate process group");
    state_.input_closed = true;
  }

  ProcessOutputSlice Read(std::uint64_t offset, std::size_t count) override {
    return log_.Read(offset, count);
  }

private:
  ProcessOutputLog log_;

  ssize_t WriteBytes(int fd, std::string_view bytes) {
#if defined(__APPLE__)
    constexpr int no_signal = 0;
#else
    constexpr int no_signal = MSG_NOSIGNAL;
#endif
    return mode_ == ProcessMode::Terminal
               ? ::write(fd, bytes.data(), bytes.size())
               : ::send(fd, bytes.data(), bytes.size(), no_signal);
  }
  std::size_t Reply(std::string_view bytes) {
    std::unique_lock input_lock(input_mutex_, std::try_to_lock);
    if (!input_lock.owns_lock())
      return 0;
    {
      std::lock_guard lock(mutex_);
      if (state_.exited || state_.input_closed)
        throw std::runtime_error("Process input is closed");
    }
    const auto count = WriteBytes(
        mode_ == ProcessMode::Terminal ? output_.Get() : input_.Get(), bytes);
    if (count > 0)
      return static_cast<std::size_t>(count);
    if (count < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
      system_error("Write terminal reply");
    return 0;
  }
  void Collect() noexcept {
    bool output_closed = false;
    bool exited = false;
    std::array<char, 16384> buffer;
    bool storage_failed = false;
    std::string replies;
    const auto observer_error = [&](const std::string &error) {
      observer_ = {};
      replies.clear();
      std::lock_guard lock(mutex_);
      state_.observer_error = error;
    };
    while (!exited || (!output_closed && !stopping_)) {
      if (runtime_limit_.count() > 0 &&
          std::chrono::steady_clock::now() - started_ >= runtime_limit_) {
        std::lock_guard lock(mutex_);
        if (!state_.runtime_expired && !reaped_ &&
            (!exited || !output_closed)) {
          if (::kill(-pid_, SIGKILL) == 0 || errno == ESRCH) {
            state_.runtime_expired = true;
            state_.input_closed = true;
          } else
            state_.output_error =
                "Process runtime limit could not stop its group";
        }
      }
      bool received_output = false;
      if (!output_closed) {
        const auto count = ::read(output_.Get(), buffer.data(), buffer.size());
        if (count > 0) {
          received_output = true;
          const auto bytes =
              std::string_view(buffer.data(), static_cast<std::size_t>(count));
          if (observer_) {
            try {
              auto reply = observer_(bytes);
              if (reply.size() > 65536 || replies.size() > 65536 - reply.size())
                throw std::runtime_error("Terminal reply buffer is full");
              replies += reply;
            } catch (const std::exception &error) {
              observer_error(error.what());
            } catch (...) {
              observer_error("Process output observer failed");
            }
          }
          if (!storage_failed) {
            try {
              log_.Append(bytes);
            } catch (const std::exception &error) {
              // Keep draining output and preserve the real process lifetime.
              storage_failed = true;
              std::lock_guard lock(mutex_);
              state_.output_error = error.what();
            }
          }
        } else if (count == 0 || (count < 0 && errno == EIO &&
                                  mode_ == ProcessMode::Terminal)) {
          output_closed = true;
          std::lock_guard lock(mutex_);
          state_.output_closed = true;
          changed_.notify_all();
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
          output_closed = true;
          std::lock_guard lock(mutex_);
          state_.output_error = std::strerror(errno);
          state_.output_closed = true;
          changed_.notify_all();
        }
      }
      if (!replies.empty()) {
        try {
          replies.erase(0, Reply(replies));
        } catch (const std::exception &error) {
          observer_error(error.what());
        }
      }
      if (!exited) {
        siginfo_t status{};
        const auto result = ::waitid(P_PID, static_cast<id_t>(pid_), &status,
                                     WEXITED | WNOHANG | WNOWAIT);
        if (result == 0 && status.si_pid == pid_) {
          exited = true;
          std::lock_guard lock(mutex_);
          state_.exited = true;
          state_.input_closed = true;
          if (status.si_code == CLD_EXITED)
            state_.exit_code = status.si_status;
          if (status.si_code == CLD_KILLED || status.si_code == CLD_DUMPED)
            state_.termination_signal = status.si_status;
          changed_.notify_all();
        } else if (result < 0 && errno != EINTR) {
          // A process-wide SIGCHLD handler must not steal owned child status.
          exited = true;
          std::lock_guard lock(mutex_);
          reaped_ = true;
          state_.exited = true;
          state_.input_closed = true;
          state_.output_error = "Process exit status is unavailable";
          changed_.notify_all();
        }
      }
      if ((!exited || !output_closed) && !received_output) {
        pollfd descriptor{output_closed ? -1 : output_.Get(), POLLIN, 0};
        ::poll(&descriptor, 1, 10);
      }
    }
    // Keep the root PID reserved until its output closes. Cancellation can
    // then reach a late writer in the original group without PID reuse.
    std::lock_guard lock(mutex_);
    if (!reaped_) {
      while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {
      }
      reaped_ = true;
    }
  }

  ProcessMode mode_;
  std::chrono::milliseconds runtime_limit_;
  const std::chrono::steady_clock::time_point started_ =
      std::chrono::steady_clock::now();
  FileDescriptor input_, output_;
  pid_t pid_ = -1;
  mutable std::mutex mutex_;
  std::timed_mutex input_mutex_;
  std::condition_variable changed_;
  ProcessState state_;
  bool reaped_ = false;
  std::atomic<bool> stopping_ = false;
  std::thread reader_;
  ProcessOutputObserver observer_;
};

std::unique_ptr<ProcessTransport>
detail::make_native_process_transport(const ProcessLaunch &launch,
                                      ProcessOutputObserver observer) {
  validate(launch);
  return std::make_unique<PosixProcessTransport>(launch, std::move(observer));
}
} // namespace naim::execution
