#pragma once

#include "naim/execution/process_session.h"
#include "naim/execution/terminal_input.h"
#include "naim/execution/terminal_screen.h"

namespace naim::execution {

struct ProcessStartRequest {
  std::string operation_id;
  std::string task_id;
  std::filesystem::path executable;
  std::vector<std::string> arguments;
  std::filesystem::path working_directory = ".";
  ProcessMode mode = ProcessMode::Pipe;
  unsigned short rows = 24, columns = 80;
  // Head attribution inside an existing authorized task. This cannot grant
  // file, executable, environment or network access. Empty denotes task work
  // without a subordinate conversation owner.
  std::string owner_scope{};
};

struct ProcessSessionLimits {
  std::uint64_t output_bytes = 8 * 1024 * 1024;
  std::size_t records = 128, live_sessions = 8;
  std::size_t input_receipts = 4096;
  std::size_t page_bytes = 256 * 1024;
  std::size_t journal_bytes = 16 * 1024 * 1024;
  std::size_t terminal_cells = 80000;
  std::chrono::milliseconds wait_timeout{30000};
  std::chrono::milliseconds input_timeout{5000};
};

enum class ProcessDisposition {
  Live,
  Finished,
  Interrupted,
  LaunchUncertain,
  NotStarted
};
enum class ProcessInspectionEffect { Unknown, NotStarted, Finished };
struct ProcessInspection {
  ProcessInspectionEffect effect = ProcessInspectionEffect::Unknown;
  ProcessState process;
  std::string evidence;
};
struct OwnedProcessState {
  std::string session_id, operation_id, task_id;
  ProcessDisposition disposition = ProcessDisposition::LaunchUncertain;
  ProcessState process;
  std::string error;
  std::string owner_scope{};
};
struct ProcessScopeStop {
  bool revocation_retained = false;
  std::string error;
  std::vector<OwnedProcessState> sessions;
  std::vector<std::string> unresolved_sessions;
};
struct OwnedTerminalSnapshot {
  TerminalFrame frame;
  std::uint64_t output_offset = 0;
  bool current = false;
};
struct EncodedTerminalSnapshot {
  std::string cbor_base64;
  std::uint64_t output_offset = 0;
  bool current = false;
  bool input_open = false;
  std::size_t history_size = 0, history_offset = 0;
};
struct ProcessInputReceipt {
  std::string operation_id;
  std::size_t bytes_written = 0;
  bool finished = false;
  std::string error;
};

struct ProcessInputCursor {
  std::uint64_t sequence = 0;
  std::optional<ProcessInputReceipt> receipt;
};

// A long-lived Head owner, not a view. The caller passes a verified principal.
// Admission MUST return a launcher confined by Hands under the current task
// grant. The owner never turns an untrusted request into an unrestricted
// executable, environment, journal path or output path itself.
class ProcessSessions final {
public:
  using Admission = std::function<ProcessLaunch(const ProcessStartRequest &)>;
  // Trusted Hands inspection only. User/model text cannot supply this result.
  using Inspector = std::function<ProcessInspection(
      const std::string &session_id, const ProcessStartRequest &)>;
  ProcessSessions(std::filesystem::path private_state, std::string principal,
                  Admission admission, ProcessSessionLimits limits = {},
                  Inspector inspector = {});
  ~ProcessSessions();
  ProcessSessions(const ProcessSessions &) = delete;
  ProcessSessions &operator=(const ProcessSessions &) = delete;

  // A refused admission returns a durable NotStarted receipt. Reusing that
  // identity cannot start the process later, even after authority changes.
  OwnedProcessState Start(const std::string &principal,
                          const ProcessStartRequest &request);
  // Close an unseen launch identity. A delayed identical Start cannot launch.
  // If already admitted, observe its retained state without another start.
  OwnedProcessState AbandonStart(const std::string &principal,
                                 const ProcessStartRequest &request);
  OwnedProcessState State(const std::string &principal,
                          const std::string &session_id);
  OwnedProcessState Wait(const std::string &principal,
                         const std::string &session_id,
                         std::chrono::milliseconds timeout);
  ProcessOutputSlice Read(const std::string &principal,
                          const std::string &session_id, std::uint64_t cursor,
                          std::size_t count);
  OwnedTerminalSnapshot Terminal(const std::string &principal,
                                 const std::string &session_id);
  EncodedTerminalSnapshot TerminalEncoded(const std::string &principal,
                                          const std::string &session_id,
                                          std::size_t history_offset = 0);
  ProcessInputReceipt Write(const std::string &principal,
                            const std::string &session_id,
                            const std::string &operation_id,
                            std::string_view bytes,
                            std::chrono::milliseconds timeout);
  // Inspect an existing raw-input receipt, or close an unseen identity without
  // delivery. A delayed identical Write cannot then deliver the input.
  ProcessInputReceipt AbandonWrite(const std::string &principal,
                                   const std::string &session_id,
                                   const std::string &operation_id,
                                   std::string_view bytes);
  ProcessInputReceipt WriteTerminal(const std::string &principal,
                                    const std::string &session_id,
                                    const std::string &operation_id,
                                    const TerminalInput &input,
                                    std::chrono::milliseconds timeout);
  // One ordered input stream per session. Only its latest receipt is retained.
  // Older sequences cannot execute again. A lost current reply is recoverable.
  ProcessInputReceipt WriteTerminalOrdered(const std::string &principal,
                                           const std::string &session_id,
                                           std::uint64_t sequence,
                                           const TerminalInput &input,
                                           std::chrono::milliseconds timeout);
  ProcessInputCursor InputCursor(const std::string &principal,
                                 const std::string &session_id);
  void Resize(const std::string &principal, const std::string &session_id,
              unsigned short rows, unsigned short columns);
  void CloseInput(const std::string &principal, const std::string &session_id);
  OwnedProcessState Stop(const std::string &principal,
                         const std::string &session_id);
  // Retain closure before stopping this owner's processes. New launch IDs in
  // the same scope remain denied after restart. An explicit later activation
  // uses a fresh scope; it cannot reopen this scope by changing command text.
  ProcessScopeStop StopScope(const std::string &principal,
                             const std::string &owner_scope);
  OwnedProcessState Reconcile(const std::string &principal,
                              const std::string &session_id);
  std::vector<OwnedProcessState> List(const std::string &principal);
  // No output inspection or journal writes. Bulk stop must still reach other
  // sessions if one archive or observation has a storage error.
  std::vector<std::string> SessionIds(const std::string &principal);
  // A shared task file owner uses this before an admitted data change.
  // The caller serializes changing process admission with that change.
  // Reads and cleanup do not need to cross this effect barrier.
  void RequireResolvedChangingEffects(const std::string &principal);
  const ProcessSessionLimits &Limits() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace naim::execution
