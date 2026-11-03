#include "naim/execution/process_protocol.h"
#include "naim/execution/binary_codec.h"
#include "naim/execution/detail/path_codec.h"

#include <algorithm>
#include <array>
#include <limits>
#include <mutex>
#include <openssl/rand.h>
#include <stdexcept>

namespace naim::execution {
namespace {
std::uint64_t number(const Json &object, const char *key,
                     std::uint64_t maximum) {
  const auto &value = object.at(key);
  if (!value.is_number_integer() ||
      (!value.is_number_unsigned() && value.get<std::int64_t>() < 0) ||
      value.get<std::uint64_t>() > maximum)
    throw std::invalid_argument(std::string("Invalid process field: ") + key);
  return value.get<std::uint64_t>();
}
void fields(const Json &request,
            std::initializer_list<std::string_view> accepted) {
  for (const auto &[name, value] : request.items()) {
    (void)value;
    if (std::find(accepted.begin(), accepted.end(), name) == accepted.end())
      throw std::invalid_argument("Unexpected process field: " + name);
  }
}
std::string identifier(const Json &request, const char *key) {
  const auto value = request.at(key).get<std::string>();
  if (value.size() < 16 || value.size() > 128 ||
      value.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
          "0123456789-_") != std::string::npos)
    throw std::invalid_argument(std::string("Invalid process ID: ") + key);
  return value;
}
std::string nonce() {
  std::array<unsigned char, 16> bytes{};
  if (RAND_bytes(bytes.data(), bytes.size()) != 1)
    throw std::runtime_error("A terminal snapshot ID is unavailable");
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  for (const auto byte : bytes) {
    result += hex[byte >> 4];
    result += hex[byte & 15];
  }
  return result;
}
const char *disposition(ProcessDisposition value) {
  switch (value) {
  case ProcessDisposition::Live:
    return "live";
  case ProcessDisposition::Finished:
    return "finished";
  case ProcessDisposition::Interrupted:
    return "interrupted";
  case ProcessDisposition::LaunchUncertain:
    return "launch_uncertain";
  case ProcessDisposition::NotStarted:
    return "not_started";
  }
  throw std::logic_error("Invalid process disposition");
}
Json state(const OwnedProcessState &owned) {
  const auto &process = owned.process;
  Json result{{"sessionId", owned.session_id},
              {"operationId", owned.operation_id},
              {"taskId", owned.task_id},
              {"ownerScope", owned.owner_scope},
              {"disposition", disposition(owned.disposition)},
              {"exited", process.exited},
              {"outputClosed", process.output_closed},
              {"inputClosed", process.input_closed},
              {"runtimeExpired", process.runtime_expired},
              {"outputError", process.output_error},
              {"observerError", process.observer_error},
              {"error", owned.error}};
  if (process.exit_code)
    result["exitCode"] = *process.exit_code;
  if (process.termination_signal)
    result["signal"] = *process.termination_signal;
  return result;
}
} // namespace
bool is_process_session_operation(std::string_view operation) {
  constexpr auto names = std::to_array<std::string_view>(
      {"process_start", "process_abandon_start", "process_list",
       "process_state", "process_wait", "process_read", "process_write",
       "process_abandon_input", "process_terminal_input",
       "process_terminal_ordered_input", "process_input_cursor",
       "process_resize", "process_close_input", "process_stop",
       "process_stop_scope", "process_reconcile", "process_terminal_capture",
       "process_terminal_part", "process_terminal_release"});
  return std::find(names.begin(), names.end(), operation) != names.end();
}
struct ProcessProtocol::Impl {
  struct Snapshot {
    std::string principal, session, capture_id, bytes;
    Json descriptor;
    std::size_t requested_history = 0;
    std::chrono::steady_clock::time_point last_access;
  };
  ProcessSessions &owner;
  ProcessProtocolLimits limits;
  std::mutex mutex;
  std::map<std::string, Snapshot> snapshots;
  Impl(ProcessSessions &owner, ProcessProtocolLimits limits)
      : owner(owner), limits(limits) {}
  void expire_snapshots() {
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(snapshots, [&](const auto &entry) {
      return now - entry.second.last_access >= limits.snapshot_idle;
    });
  }
  Json capture(const std::string &principal, const std::string &session,
               const std::string &capture, std::size_t history_offset) {
    // Authentication precedes cache lookup. A cached frame grants no process
    // authority, and a resumed capture must retain its original source.
    owner.State(principal, session);
    std::lock_guard guard(mutex);
    expire_snapshots();
    std::size_t used = 0;
    for (auto &[id, snapshot] : snapshots) {
      (void)id;
      used += snapshot.bytes.size();
      if (snapshot.principal == principal && snapshot.capture_id == capture) {
        if (snapshot.session != session ||
            snapshot.requested_history != history_offset)
          throw std::runtime_error(
              "A capture ID cannot name another session or viewport");
        snapshot.last_access = std::chrono::steady_clock::now();
        return snapshot.descriptor;
      }
    }
    if (snapshots.size() >= limits.snapshots)
      throw std::runtime_error(
          "Release a terminal snapshot before another capture");
    auto frame = owner.TerminalEncoded(principal, session, history_offset);
    auto bytes = std::move(frame.cbor_base64);
    if (used > limits.snapshot_bytes ||
        bytes.size() > limits.snapshot_bytes - used)
      throw std::runtime_error("Terminal snapshot storage is full");
    const auto id = nonce();
    Json descriptor{{"snapshotId", id},
                    {"sessionId", session},
                    {"captureId", capture},
                    {"encodedBytes", bytes.size()},
                    {"partBytes", limits.part_bytes},
                    {"outputOffset", frame.output_offset},
                    {"current", frame.current},
                    {"inputOpen", frame.input_open},
                    {"historySize", frame.history_size},
                    {"historyOffset", frame.history_offset},
                    {"format", "maglev-terminal-cbor-base64-v2"}};
    snapshots.emplace(id, Snapshot{principal, session, capture,
                                   std::move(bytes), descriptor, history_offset,
                                   std::chrono::steady_clock::now()});
    return descriptor;
  }
};
ProcessProtocol::ProcessProtocol(ProcessSessions &owner,
                                 ProcessProtocolLimits limits)
    : impl_(std::make_unique<Impl>(owner, limits)) {
  if (!limits.part_bytes || limits.part_bytes > 256 * 1024 ||
      !limits.snapshots || !limits.snapshot_bytes ||
      limits.snapshot_bytes > 64ULL * 1024 * 1024 ||
      limits.snapshot_idle.count() <= 0 ||
      limits.snapshot_idle > std::chrono::minutes(10))
    throw std::invalid_argument("Invalid process transport policy");
}
ProcessProtocol::~ProcessProtocol() = default;
Json ProcessProtocol::Call(const std::string &principal,
                           const std::string &operation, const Json &request) {
  auto &owner = impl_->owner;
  const auto &limits = owner.Limits();
  if (!request.is_object() || !is_process_session_operation(operation) ||
      request.dump().size() > 512 * 1024)
    throw std::invalid_argument(
        "Invalid process request or control frame size");
  Json result{
      {"status", "ok"},
      {"policy",
       {{"pageBytes", std::min(limits.page_bytes, impl_->limits.part_bytes)},
        {"requestBytes", 512 * 1024},
        {"inputReceiptRecords", limits.input_receipts},
        {"orderedInputReceiptRecords", 1},
        {"journalBytes", limits.journal_bytes},
        {"waitTimeoutMs", limits.wait_timeout.count()},
        {"inputTimeoutMs", limits.input_timeout.count()},
        {"liveSessions", limits.live_sessions},
        {"sessionRecords", limits.records},
        {"scopeClosureRecords", limits.records},
        {"outputBytes", limits.output_bytes},
        {"terminalCells", limits.terminal_cells},
        {"snapshotBytes", impl_->limits.snapshot_bytes},
        {"snapshotRecords", impl_->limits.snapshots},
        {"snapshotIdleMs", impl_->limits.snapshot_idle.count()},
        {"historyLines", kTerminalHistoryLines}}}};
  if (operation == "process_list") {
    fields(request, {});
    result["sessions"] = Json::array();
    for (const auto &session : owner.List(principal))
      result["sessions"].push_back(state(session));
    return result;
  }
  if (operation == "process_start" || operation == "process_abandon_start") {
    fields(request, {"operationId", "taskId", "executable", "arguments",
                     "directory", "terminal", "rows", "columns", "ownerScope"});
    ProcessStartRequest start;
    start.operation_id = identifier(request, "operationId");
    start.task_id = request.at("taskId").get<std::string>();
    start.owner_scope = request.value("ownerScope", std::string{});
    start.executable =
        detail::path_from_bytes(request.at("executable").get<std::string>());
    start.arguments = request.at("arguments").get<std::vector<std::string>>();
    start.working_directory =
        detail::path_from_bytes(request.at("directory").get<std::string>());
    start.mode = request.at("terminal").get<bool>() ? ProcessMode::Terminal
                                                    : ProcessMode::Pipe;
    start.rows = number(request, "rows", 1000);
    start.columns = number(request, "columns", 1000);
    result["session"] = state(operation == "process_start"
                                  ? owner.Start(principal, start)
                                  : owner.AbandonStart(principal, start));
    if (operation == "process_start" &&
        result.at("session").at("disposition") == "not_started") {
      result["status"] = "error";
      result["code"] = "process_not_started";
      result["message"] = result.at("session").at("error");
    }
    return result;
  }
  if (operation == "process_stop_scope") {
    fields(request, {"ownerScope"});
    const auto scope = identifier(request, "ownerScope");
    const auto stopped = owner.StopScope(principal, scope);
    result["ownerScope"] = scope;
    result["revocationRetained"] = stopped.revocation_retained;
    result["sessions"] = Json::array();
    for (const auto &session : stopped.sessions)
      result["sessions"].push_back(state(session));
    result["unresolvedSessionIds"] = stopped.unresolved_sessions;
    if (!stopped.revocation_retained || !stopped.unresolved_sessions.empty()) {
      result["status"] = "pending";
      result["code"] = "process_scope_stop_pending";
      result["message"] =
          stopped.error.empty()
              ? "Some retained processes need trusted inspection"
              : stopped.error;
    }
    return result;
  }
  const auto session = identifier(request, "sessionId");
  if (operation == "process_state" || operation == "process_stop" ||
      operation == "process_reconcile" || operation == "process_close_input") {
    fields(request, {"sessionId"});
    if (operation == "process_close_input")
      owner.CloseInput(principal, session);
    const auto observed =
        operation == "process_stop"        ? owner.Stop(principal, session)
        : operation == "process_reconcile" ? owner.Reconcile(principal, session)
                                           : owner.State(principal, session);
    result["session"] = state(observed);
  } else if (operation == "process_wait") {
    fields(request, {"sessionId", "timeoutMs"});
    const auto observed =
        owner.Wait(principal, session,
                   std::chrono::milliseconds(number(
                       request, "timeoutMs", limits.wait_timeout.count())));
    result["session"] = state(observed);
    result["waitTimedOut"] = observed.disposition == ProcessDisposition::Live;
  } else if (operation == "process_input_cursor") {
    fields(request, {"sessionId"});
    const auto cursor = owner.InputCursor(principal, session);
    result["inputCursor"] = {{"sessionId", session},
                             {"sequence", cursor.sequence}};
    if (cursor.receipt)
      result["inputCursor"]["receipt"] = {
          {"operationId", cursor.receipt->operation_id},
          {"bytesWritten", cursor.receipt->bytes_written},
          {"finished", cursor.receipt->finished},
          {"error", cursor.receipt->error}};
  } else if (operation == "process_read") {
    fields(request, {"sessionId", "cursor", "count"});
    const auto output = owner.Read(
        principal, session,
        number(request, "cursor", std::numeric_limits<std::uint64_t>::max()),
        number(request, "count",
               std::min(limits.page_bytes, impl_->limits.part_bytes)));
    result["output"] = {{"sessionId", session},
                        {"firstOffset", output.first_offset},
                        {"nextOffset", output.next_offset},
                        {"endOffset", output.end_offset},
                        {"expired", output.expired},
                        {"contentBase64", encode_binary_base64(output.bytes)}};
  } else if (operation == "process_write" ||
             operation == "process_abandon_input" ||
             operation == "process_terminal_input" ||
             operation == "process_terminal_ordered_input") {
    const auto timeout = std::chrono::milliseconds(
        number(request, "timeoutMs", limits.input_timeout.count()));
    const auto sequence =
        operation == "process_terminal_ordered_input"
            ? number(request, "sequence",
                     std::numeric_limits<std::uint64_t>::max())
            : 0;
    const auto id = operation == "process_terminal_ordered_input"
                        ? "terminal-sequence-" + std::to_string(sequence)
                        : identifier(request, "operationId");
    ProcessInputReceipt receipt;
    if (operation == "process_write" || operation == "process_abandon_input") {
      fields(request,
             {"sessionId", "operationId", "contentBase64", "timeoutMs"});
      const auto bytes = decode_binary_base64(
          request.at("contentBase64").get<std::string>(),
          std::min(limits.page_bytes, impl_->limits.part_bytes));
      receipt = operation == "process_write"
                    ? owner.Write(principal, session, id, bytes, timeout)
                    : owner.AbandonWrite(principal, session, id, bytes);
    } else if (operation == "process_terminal_ordered_input") {
      fields(request, {"sessionId", "sequence", "input", "timeoutMs"});
      receipt = owner.WriteTerminalOrdered(
          principal, session, sequence,
          parse_terminal_input(request.at("input")), timeout);
      result["sequence"] = sequence;
    } else {
      fields(request, {"sessionId", "operationId", "input", "timeoutMs"});
      receipt = owner.WriteTerminal(principal, session, id,
                                    parse_terminal_input(request.at("input")),
                                    timeout);
    }
    result["input"] = {
        {"sessionId", session},
        {"operationId", receipt.operation_id},
        {"bytesWritten", receipt.bytes_written},
        {"finished", receipt.finished},
        {"error", receipt.error},
        {"effect", !receipt.finished ? "unknown"
                   : receipt.bytes_written == 0 && !receipt.error.empty()
                       ? "not_applied"
                       : "applied"}};
  } else if (operation == "process_resize") {
    fields(request, {"sessionId", "rows", "columns"});
    owner.Resize(principal, session, number(request, "rows", 1000),
                 number(request, "columns", 1000));
  } else if (operation == "process_terminal_capture") {
    fields(request, {"sessionId", "captureId", "historyOffset"});
    result["snapshot"] = impl_->capture(
        principal, session, identifier(request, "captureId"),
        request.contains("historyOffset")
            ? number(request, "historyOffset", kTerminalHistoryLines)
            : 0);
  } else if (operation == "process_terminal_part") {
    fields(request, {"sessionId", "snapshotId", "offset", "count"});
    owner.State(principal, session);
    const auto id = identifier(request, "snapshotId");
    const auto offset = number(request, "offset", impl_->limits.snapshot_bytes);
    const auto count = number(request, "count", impl_->limits.part_bytes);
    std::lock_guard guard(impl_->mutex);
    impl_->expire_snapshots();
    const auto found = impl_->snapshots.find(id);
    if (found == impl_->snapshots.end() ||
        found->second.principal != principal ||
        found->second.session != session || offset > found->second.bytes.size())
      throw std::runtime_error(
          "Terminal snapshot or part is unavailable for this session");
    result["snapshot"] = found->second.descriptor;
    found->second.last_access = std::chrono::steady_clock::now();
    result["offset"] = offset;
    result["encodedPart"] = found->second.bytes.substr(offset, count);
  } else if (operation == "process_terminal_release") {
    fields(request, {"sessionId", "captureId"});
    owner.State(principal, session);
    const auto capture = identifier(request, "captureId");
    std::lock_guard guard(impl_->mutex);
    for (auto it = impl_->snapshots.begin(); it != impl_->snapshots.end();) {
      if (it->second.principal == principal &&
          it->second.capture_id == capture) {
        if (it->second.session != session)
          throw std::runtime_error("A capture ID belongs to another session");
        it = impl_->snapshots.erase(it);
      } else
        ++it;
    }
  }
  return result;
}
} // namespace naim::execution
