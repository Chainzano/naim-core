#pragma once

#include "naim/execution/process_output_log.h"

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace naim::execution {

class ProcessTransport;
using ProcessOutputObserver = std::function<std::string(std::string_view)>;
enum class ProcessMode { Pipe, Terminal };
enum class ProcessResourceAccess { Observe, Change };

// This is the native process adapter, not an authorization or sandbox boundary.
// The execution owner must admit the launcher and its resource scope first.
struct ProcessLaunch {
  std::filesystem::path executable;
  std::vector<std::string> arguments;
  std::filesystem::path working_directory;
  std::map<std::string, std::string> environment;
  ProcessMode mode = ProcessMode::Pipe;
  unsigned short rows = 24;
  unsigned short columns = 80;
  std::filesystem::path output_path;
  std::uint64_t output_capacity = 8 * 1024 * 1024;
  // Zero leaves the lifetime to the trusted task policy and explicit stop.
  std::chrono::milliseconds runtime_limit{0};
  // Describes confinement enforced by the trusted admission adapter. This
  // native adapter does not make an executable observational by naming it.
  ProcessResourceAccess resource_access = ProcessResourceAccess::Change;
  // Set only by trusted admission. A transport failure never selects a local
  // executable as a fallback. The provider owns real process state and I/O.
  std::function<std::unique_ptr<ProcessTransport>(const ProcessLaunch &,
                                                  ProcessOutputObserver)>
      transport_factory;
  // Trusted Linux admission only. This flag is not a request field.
  bool linux_sandbox = false;
  // Optional operator-provided cgroup v2 for the complete sandbox process tree.
  std::filesystem::path linux_cgroup = {};
};

struct ProcessState {
  bool exited = false;
  bool output_closed = false;
  bool input_closed = false;
  bool runtime_expired = false;
  std::optional<int> exit_code;
  std::optional<int> termination_signal;
  std::string output_error;
  std::string observer_error;
};

// Trusted native/Hands adapter. State and completion describe the real process,
// not an RPC client or proxy process. A disconnected control channel must not
// invent a process exit, a successful write, output closure or a retry.
// The provider retains the bounded output at launch.output_path and feeds the
// observer before bytes are evicted. Views do not own this transport's
// lifetime.
class ProcessTransport {
public:
  virtual ~ProcessTransport() = default;
  virtual ProcessState State() const = 0;
  virtual ProcessState Wait(std::chrono::milliseconds timeout) = 0;
  virtual ProcessOutputSlice Read(std::uint64_t offset, std::size_t count) = 0;
  virtual std::size_t Write(std::string_view bytes,
                            std::chrono::milliseconds timeout) = 0;
  virtual void CloseInput() = 0;
  virtual void Resize(unsigned short rows, unsigned short columns) = 0;
  virtual void Terminate() = 0;
};

// A session belongs to the execution owner. A view or wait timeout must not
// destroy it. Destruction stops the owned process and joins output collection.
class ProcessSession final {
public:
  // The trusted owner can retain a terminal before bounded output is evicted.
  // The callback runs on the collector thread and returns terminal replies.
  // Its failure does not change the actual process outcome or stop draining.
  using OutputObserver = ProcessOutputObserver;
  explicit ProcessSession(const ProcessLaunch &launch,
                          OutputObserver observer = {});
  ~ProcessSession();
  ProcessSession(const ProcessSession &) = delete;
  ProcessSession &operator=(const ProcessSession &) = delete;

  ProcessState State() const;
  ProcessState Wait(std::chrono::milliseconds timeout);
  ProcessOutputSlice Read(std::uint64_t offset, std::size_t count);
  std::size_t Write(std::string_view bytes, std::chrono::milliseconds timeout);
  void CloseInput();
  void Resize(unsigned short rows, unsigned short columns);
  void Terminate();

private:
  std::unique_ptr<ProcessTransport> transport_;
};

} // namespace naim::execution
