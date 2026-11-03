#include "naim/execution/process_sessions.h"

#include "naim/execution/binary_codec.h"
#include "naim/execution/detail/path_codec.h"
#include "naim/execution/detail/task_file_descriptor.h"
#include "naim/execution/detail/terminal_snapshot.h"
#include "naim/execution/json.h"
#include "naim/execution/task_files.h"

#include <array>
#include <atomic>
#include <limits>
#include <memory>
#include <mutex>
#include <openssl/evp.h>
#include <set>
#include <stdexcept>
#include <utility>
#if defined(_WIN32)
#include "naim/execution/detail/windows_support.h"
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim::execution {
namespace {
std::string digest(std::string_view value) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
  unsigned int size = 0;
  if (EVP_Digest(value.data(), value.size(), bytes.data(), &size, EVP_sha256(),
                 nullptr) != 1)
    throw std::runtime_error("Process identity hash is unavailable");
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  for (unsigned int i = 0; i < size; ++i) {
    result += hex[bytes[i] >> 4];
    result += hex[bytes[i] & 15];
  }
  return result;
}
void identifier(const std::string &value) {
  if (value.size() < 16 || value.size() > 128 ||
      value.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
          "0123456789-_") != std::string::npos)
    throw std::invalid_argument("Invalid process operation ID");
}
void dimensions(unsigned short rows, unsigned short columns,
                const ProcessSessionLimits &limits) {
  if (!rows || !columns || rows > 1000 || columns > 1000 ||
      std::size_t(rows) * columns > limits.terminal_cells)
    throw std::invalid_argument("Terminal size exceeds the execution policy");
}
Json request_json(const ProcessStartRequest &request) {
  return Json{{"operationId", request.operation_id},
              {"taskId", request.task_id},
              {"ownerScope", request.owner_scope},
              {"executable", detail::path_bytes(request.executable)},
              {"arguments", request.arguments},
              {"directory", detail::path_bytes(request.working_directory)},
              {"terminal", request.mode == ProcessMode::Terminal},
              {"rows", request.rows},
              {"columns", request.columns}};
}
ProcessStartRequest parse_request(const Json &json) {
  ProcessStartRequest result;
  result.operation_id = json.at("operationId").get<std::string>();
  result.task_id = json.at("taskId").get<std::string>();
  result.owner_scope = json.at("ownerScope").get<std::string>();
  if (!result.owner_scope.empty())
    identifier(result.owner_scope);
  result.executable =
      detail::path_from_bytes(json.at("executable").get<std::string>());
  result.arguments = json.at("arguments").get<std::vector<std::string>>();
  result.working_directory =
      detail::path_from_bytes(json.at("directory").get<std::string>());
  result.mode = json.at("terminal").get<bool>() ? ProcessMode::Terminal
                                                : ProcessMode::Pipe;
  for (const auto *field : {"rows", "columns"})
    if (!json.at(field).is_number_unsigned() ||
        json.at(field).get<std::uint64_t>() < 1 ||
        json.at(field).get<std::uint64_t>() > 1000)
      throw std::runtime_error("Invalid saved process terminal size");
  result.rows = json.at("rows").get<unsigned short>();
  result.columns = json.at("columns").get<unsigned short>();
  return result;
}
Json state_json(const ProcessState &state) {
  Json result{{"exited", state.exited},
              {"outputClosed", state.output_closed},
              {"inputClosed", state.input_closed},
              {"runtimeExpired", state.runtime_expired},
              {"outputError", state.output_error},
              {"observerError", state.observer_error}};
  if (state.exit_code)
    result["exitCode"] = *state.exit_code;
  if (state.termination_signal)
    result["signal"] = *state.termination_signal;
  return result;
}
ProcessState parse_state(const Json &json) {
  ProcessState result;
  result.exited = json.at("exited").get<bool>();
  result.output_closed = json.at("outputClosed").get<bool>();
  result.input_closed = json.at("inputClosed").get<bool>();
  result.runtime_expired = json.at("runtimeExpired").get<bool>();
  result.output_error = json.at("outputError").get<std::string>();
  result.observer_error = json.at("observerError").get<std::string>();
  if (json.contains("exitCode"))
    result.exit_code = json.at("exitCode").get<int>();
  if (json.contains("signal"))
    result.termination_signal = json.at("signal").get<int>();
  return result;
}
struct RetainedTerminal {
  RetainedTerminal(int rows, int columns) : screen(rows, columns) {}
  std::mutex mutex;
  TerminalScreen screen;
  std::uint64_t offset = 0;
  std::uint64_t revision = 0;
};
ProcessDisposition disposition(const std::string &value) {
  if (value == "live")
    return ProcessDisposition::Live;
  if (value == "finished")
    return ProcessDisposition::Finished;
  if (value == "interrupted")
    return ProcessDisposition::Interrupted;
  if (value == "launch_uncertain")
    return ProcessDisposition::LaunchUncertain;
  if (value == "not_started")
    return ProcessDisposition::NotStarted;
  throw std::runtime_error("Invalid process journal state");
}
void require_resolved_changing_effect(const Json &record) {
  const auto state = disposition(record.at("disposition").get<std::string>());
  if (record.at("resourceAccess") == "change" &&
      (state == ProcessDisposition::Interrupted ||
       state == ProcessDisposition::LaunchUncertain))
    throw std::runtime_error("An unresolved process outcome requires Hands "
                             "observation before another task write");
}
} // namespace

struct ProcessSessions::Impl {
  struct Record {
    std::mutex mutex;
    Json data;
    std::string saved;
    std::shared_ptr<ProcessSession> process;
    std::shared_ptr<RetainedTerminal> terminal;
    std::unique_ptr<ProcessOutputLog> archive;
    std::optional<OwnedTerminalSnapshot> snapshot;
    std::uint64_t snapshot_revision = 0;
    bool dirty = true;
    std::atomic<bool> scope_closed{false};
    std::string owner_scope;
  };
  ProcessInputReceipt write(const std::shared_ptr<Record> &record,
                            const std::string &operation_id,
                            const std::string &fingerprint,
                            const std::function<std::string()> &prepare,
                            std::chrono::milliseconds timeout,
                            std::uint64_t sequence = 0);
  ProcessInputReceipt write_terminal(const std::shared_ptr<Record> &record,
                                     const std::string &operation_id,
                                     const TerminalInput &input,
                                     std::chrono::milliseconds timeout,
                                     std::uint64_t sequence = 0);
  std::filesystem::path directory;
  std::string principal;
  Admission admission;
  Inspector inspector;
  ProcessSessionLimits limits;
  std::mutex mutex;
  std::map<std::string, std::shared_ptr<Record>> records;
  std::set<std::string> closed_scopes;
  std::set<std::string> retained_closed_scopes;
#if !defined(_WIN32)
  detail::TaskFileDescriptor lock;
#else
  detail::windows::Handle lock;
#endif

  void authenticate(const std::string &caller) const {
    if (caller.empty() || caller != principal)
      throw std::runtime_error("Process session belongs to another principal");
  }
  std::filesystem::path output_path(const Record &record) const {
    return directory /
           (record.data.at("sessionId").get<std::string>() + ".output");
  }
  void persist(Record &record) {
    if (!record.dirty)
      return;
    auto text = record.data.dump();
    if (text.size() > limits.journal_bytes)
      throw std::runtime_error("Process journal exceeds the storage policy");
    if (text != record.saved) {
      TaskFile::write(directory,
                      record.data.at("sessionId").get<std::string>() + ".json",
                      text, {});
      record.saved = std::move(text);
    }
    record.dirty = false;
  }
  bool capture_terminal(Record &record);
  void retain_frame(Record &record) {
    if (record.terminal) {
      std::lock_guard lock(record.terminal->mutex);
      if (record.snapshot &&
          record.snapshot_revision == record.terminal->revision)
        return;
      auto frame = record.terminal->screen.Frame();
      record.data["terminalFrameCbor"] =
          detail::encode_terminal_snapshot(frame, record.terminal->offset);
      record.snapshot = OwnedTerminalSnapshot{std::move(frame),
                                              record.terminal->offset, false};
      record.snapshot_revision = record.terminal->revision;
      record.dirty = true;
    }
  }
  OwnedProcessState observe(Record &record) {
    if (record.process) {
      const auto state = record.process->State();
      auto observed = state_json(state);
      if (record.data.at("process") != observed) {
        record.data["process"] = std::move(observed);
        record.dirty = true;
      }
      if (state.exited && state.output_closed) {
        if (record.data.at("disposition") != "finished") {
          record.data["disposition"] = "finished";
          record.dirty = true;
        }
        if (!record.data.contains("archive") && state.output_error.empty()) {
          const auto end = record.process->Read(0, 0).end_offset;
          TaskFilePolicy output_policy;
          output_policy.allow_concurrent_writes = true;
          const auto bytes =
              TaskFile(directory, output_path(record).filename(), output_policy)
                  .read_bytes(
                      record.data.at("outputCapacity").get<std::uint64_t>());
          record.data["archive"] =
              Json{{"end", end}, {"sha256", digest(bytes)}};
          record.dirty = true;
        }
        retain_frame(record);
        if (record.data.at("terminalComplete") !=
            state.observer_error.empty()) {
          record.data["terminalComplete"] = state.observer_error.empty();
          record.dirty = true;
        }
      }
    }
    persist(record);
    return {record.data.at("sessionId").get<std::string>(),
            record.data.at("request").at("operationId").get<std::string>(),
            record.data.at("request").at("taskId").get<std::string>(),
            disposition(record.data.at("disposition").get<std::string>()),
            parse_state(record.data.at("process")),
            record.data.value("error", std::string{}),
            record.owner_scope};
  }
  // Caller holds the registry lock and has checked capacity and identity.
  // This is before ProcessSession construction, so no requested process ran.
  OwnedProcessState close_launch(const std::string &id, const Json &requested,
                                 const std::string &error) {
    ProcessState state;
    state.exited = state.input_closed = state.output_closed = true;
    auto record = std::make_shared<Record>();
    record->owner_scope = requested.at("ownerScope").get<std::string>();
    record->data = {{"version", 2},
                    {"principal", principal},
                    {"sessionId", id},
                    {"request", requested},
                    {"disposition", "not_started"},
                    {"process", state_json(state)},
                    {"inputs", Json::object()},
                    {"orderedInput", {{"sequence", std::uint64_t{0}}}},
                    {"outputCapacity", limits.output_bytes},
                    {"terminalComplete", false},
                    {"resourceAccess", "observe"},
                    {"error", error}};
    records.emplace(id, record);
    persist(*record);
    return observe(*record);
  }
  std::shared_ptr<Record> get(const std::string &caller,
                              const std::string &id) {
    authenticate(caller);
    std::lock_guard guard(mutex);
    const auto found = records.find(id);
    if (found == records.end())
      throw std::runtime_error("Process session was not found for this owner");
    return found->second;
  }
  std::shared_ptr<ProcessSession> attached(Record &record) {
    if (!record.process)
      throw std::runtime_error("Process owner restarted; observe the execution "
                               "outcome through Hands before another effect");
    return record.process;
  }
};

ProcessSessions::ProcessSessions(std::filesystem::path private_state,
                                 std::string principal, Admission admission,
                                 ProcessSessionLimits limits,
                                 Inspector inspector)
    : impl_(std::make_unique<Impl>()) {
  if (principal.empty() || !admission || !private_state.is_absolute() ||
      !limits.records || !limits.live_sessions || !limits.input_receipts ||
      !limits.output_bytes || !limits.page_bytes || !limits.journal_bytes ||
      !limits.terminal_cells || limits.wait_timeout.count() < 0 ||
      limits.input_timeout.count() < 0)
    throw std::invalid_argument(
        "A process owner requires authority and limits");
  auto &owner = *impl_;
  owner.principal = std::move(principal);
  owner.admission = std::move(admission);
  owner.inspector = std::move(inspector);
  owner.limits = limits;
  if (std::filesystem::is_symlink(
          std::filesystem::symlink_status(private_state)))
    throw std::runtime_error("Process state cannot be a symbolic link");
#if defined(_WIN32)
  detail::windows::private_directory(private_state);
#else
  if (std::filesystem::create_directories(private_state))
    std::filesystem::permissions(private_state,
                                 std::filesystem::perms::owner_all);
#endif
  owner.directory = std::filesystem::canonical(private_state);
#if !defined(_WIN32)
  struct stat metadata{};
  if (::stat(owner.directory.c_str(), &metadata) != 0 ||
      metadata.st_uid != ::geteuid() || (metadata.st_mode & 077) != 0)
    throw std::runtime_error("Process state must be a private owner folder");
  owner.lock = detail::TaskFileDescriptor(
      ::open((owner.directory / "owner.lock").c_str(),
             O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (owner.lock.value < 0 || ::fstat(owner.lock.value, &metadata) != 0 ||
      !S_ISREG(metadata.st_mode) || metadata.st_nlink != 1 ||
      metadata.st_uid != ::geteuid() || (metadata.st_mode & 077) != 0 ||
      ::flock(owner.lock.value, LOCK_EX | LOCK_NB) != 0)
    throw std::runtime_error("Process state already has an owner or is unsafe");
#else
  auto parent = detail::windows::open_directory(owner.directory);
  owner.lock = detail::windows::open_relative(
      parent.get(), L"owner.lock", GENERIC_READ | GENERIC_WRITE | WRITE_DAC,
      false, true);
  if (detail::windows::information(owner.lock.get()).nNumberOfLinks != 1)
    throw std::runtime_error("Process state lock cannot be a hard link");
  detail::windows::secure(owner.lock.get());
  OVERLAPPED position{};
  if (!LockFileEx(owner.lock.get(),
                  LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
                  MAXDWORD, MAXDWORD, &position))
    throw std::runtime_error("Process state already has an owner");
#endif
  for (const auto &file :
       std::filesystem::directory_iterator(owner.directory)) {
    if (file.path().extension() != ".scope-closed")
      continue;
    if (owner.closed_scopes.size() >= limits.records)
      throw std::runtime_error(
          "Saved process scope closures exceed storage policy");
    const auto closed = Json::parse(
        TaskFile(owner.directory, file.path().filename(), {}).read_bytes(4096));
    const auto scope = closed.at("ownerScope").get<std::string>();
    identifier(scope);
    if (closed.size() != 3 ||
        closed.at("schema") != "naim.process-scope-close.v1" ||
        closed.at("principal") != owner.principal ||
        file.path().filename() != "scope-" + digest(scope) + ".scope-closed" ||
        !owner.closed_scopes.insert(scope).second)
      throw std::runtime_error("Invalid retained process scope closure");
    owner.retained_closed_scopes.insert(scope);
  }
  for (const auto &file :
       std::filesystem::directory_iterator(owner.directory)) {
    if (file.path().extension() != ".json")
      continue;
    if (owner.records.size() >= limits.records)
      throw std::runtime_error(
          "Saved process count exceeds the storage policy");
    auto record = std::make_shared<Impl::Record>();
    record->saved = TaskFile(owner.directory, file.path().filename(), {})
                        .read_bytes(limits.journal_bytes);
    record->data = Json::parse(record->saved);
    record->dirty = false;
    const auto &data = record->data;
    const auto id = data.at("sessionId").get<std::string>();
    const auto operation =
        data.at("request").at("operationId").get<std::string>();
    identifier(operation);
    if (data.at("version") != 2)
      throw std::runtime_error("Saved process journal requires version 2");
    const auto saved_request = parse_request(data.at("request"));
    dimensions(saved_request.rows, saved_request.columns, limits);
    const auto expected_id =
        digest(Json::array({owner.principal, owner.directory.generic_string(),
                            operation})
                   .dump());
    if (data.at("principal") != owner.principal ||
        file.path().filename() != id + ".json" || id != expected_id ||
        !data.at("inputs").is_object() ||
        data.at("inputs").size() > limits.input_receipts ||
        (data.at("resourceAccess") != "observe" &&
         data.at("resourceAccess") != "change"))
      throw std::runtime_error("Process journal scope or shape is invalid");
    for (const auto &[input_id, input] : data.at("inputs").items()) {
      identifier(input_id);
      if (!input.at("fingerprint").is_string() ||
          input.at("fingerprint").get<std::string>().size() != 64 ||
          !input.at("finished").is_boolean() ||
          !input.at("written").is_number_unsigned() ||
          input.at("written").get<std::uint64_t>() > limits.page_bytes)
        throw std::runtime_error("Invalid saved process input receipt");
    }
    const auto &ordered = data.at("orderedInput");
    if (!ordered.is_object() || !ordered.at("sequence").is_number_unsigned())
      throw std::runtime_error("Invalid saved terminal input cursor");
    if (ordered.at("sequence").get<std::uint64_t>()) {
      const auto &receipt = ordered.at("receipt");
      if (!receipt.at("fingerprint").is_string() ||
          receipt.at("fingerprint").get<std::string>().size() != 64 ||
          !receipt.at("finished").is_boolean() ||
          !receipt.at("written").is_number_unsigned() ||
          receipt.at("written").get<std::uint64_t>() > limits.page_bytes)
        throw std::runtime_error("Invalid saved ordered terminal receipt");
    }
    if (!data.at("outputCapacity").is_number_unsigned() ||
        !data.at("outputCapacity").get<std::uint64_t>() ||
        data.at("outputCapacity").get<std::uint64_t>() > limits.output_bytes)
      throw std::runtime_error(
          "Saved process output exceeds the retention policy");
    const auto saved_state = parse_state(data.at("process"));
    const auto saved_disposition =
        disposition(data.at("disposition").get<std::string>());
    if (saved_disposition == ProcessDisposition::Finished &&
        (!saved_state.exited || !saved_state.output_closed))
      throw std::runtime_error(
          "Completed process journal has no terminal result");
    if (data.contains("terminalFrameCbor"))
      record->snapshot = detail::decode_terminal_snapshot(
          data.at("terminalFrameCbor").get<std::string>(), limits);
    record->scope_closed =
        owner.closed_scopes.contains(saved_request.owner_scope);
    record->owner_scope = saved_request.owner_scope;
    owner.records.emplace(id, std::move(record));
  }
  // Validate every record before modifying any. A crash never authorizes a
  // repeated launch or input, and a saved PID is never a reattachment token.
  for (auto &[id, record] : owner.records) {
    (void)id;
    if (record->data.at("disposition") == "live") {
      record->data["disposition"] = "interrupted";
      record->data["terminalComplete"] = false;
      record->data["error"] =
          "Process owner restarted; execution outcome is unknown";
      record->dirty = true;
    }
    owner.persist(*record);
  }
}

ProcessSessions::~ProcessSessions() {
  if (!impl_)
    return;
  for (auto &[id, record] : impl_->records) {
    (void)id;
    if (!record->process)
      continue;
    try {
      record->process->Terminate();
      record->process->Wait(std::chrono::milliseconds(1000));
      impl_->observe(*record);
    } catch (...) {
      // The prepared journal is retained. Destruction still stops and joins
      // the native owner; restart must not replay a missing acknowledgement.
    }
    record->process.reset();
  }
}

std::vector<std::string>
ProcessSessions::SessionIds(const std::string &principal) {
  impl_->authenticate(principal);
  std::lock_guard guard(impl_->mutex);
  std::vector<std::string> result;
  result.reserve(impl_->records.size());
  for (const auto &[id, record] : impl_->records) {
    (void)record;
    result.push_back(id);
  }
  return result;
}

OwnedProcessState
ProcessSessions::AbandonStart(const std::string &principal,
                              const ProcessStartRequest &request) {
  auto &owner = *impl_;
  owner.authenticate(principal);
  identifier(request.operation_id);
  if (!request.owner_scope.empty())
    identifier(request.owner_scope);
  if (request.task_id.empty())
    throw std::invalid_argument("A launch identity must belong to a task");
  dimensions(request.rows, request.columns, owner.limits);
  const auto requested = request_json(request);
  if (requested.dump().size() > owner.limits.page_bytes)
    throw std::runtime_error("Process launch exceeds the payload policy");
  const auto id =
      digest(Json::array({principal, owner.directory.generic_string(),
                          request.operation_id})
                 .dump());
  std::lock_guard registry(owner.mutex);
  if (const auto found = owner.records.find(id); found != owner.records.end()) {
    std::lock_guard record_lock(found->second->mutex);
    if (found->second->data.at("request") != requested)
      throw std::runtime_error(
          "Process operation ID was reused with another request");
    return owner.observe(*found->second);
  }
  if (owner.records.size() >= owner.limits.records)
    throw std::runtime_error("Process record storage is full");
  return owner.close_launch(
      id, requested, "Launch admission is closed. No process was started.");
}

OwnedProcessState ProcessSessions::Start(const std::string &principal,
                                         const ProcessStartRequest &request) {
  auto &owner = *impl_;
  owner.authenticate(principal);
  identifier(request.operation_id);
  if (!request.owner_scope.empty())
    identifier(request.owner_scope);
  if (request.task_id.empty())
    throw std::invalid_argument("A process must belong to an authorized task");
  dimensions(request.rows, request.columns, owner.limits);
  const auto requested = request_json(request);
  if (requested.dump().size() > owner.limits.page_bytes)
    throw std::runtime_error("Process launch exceeds the payload policy");
  const auto id =
      digest(Json::array({principal, owner.directory.generic_string(),
                          request.operation_id})
                 .dump());
  std::lock_guard registry(owner.mutex);
  if (const auto found = owner.records.find(id); found != owner.records.end()) {
    std::lock_guard record_lock(found->second->mutex);
    if (found->second->data.at("request") != requested)
      throw std::runtime_error(
          "Process operation ID was reused with another request");
    return owner.observe(*found->second);
  }
  if (owner.records.size() >= owner.limits.records)
    throw std::runtime_error("Process record storage is full");
  const bool closed =
      owner.closed_scopes.contains(request.owner_scope) ||
      std::any_of(owner.records.begin(), owner.records.end(),
                  [&](const auto &entry) {
                    return entry.second->owner_scope == request.owner_scope &&
                           entry.second->scope_closed.load();
                  });
  if (closed)
    return owner.close_launch(id, requested,
                              "The process owner scope is closed");
  ProcessLaunch launch;
  try {
    launch = owner.admission(request);
    if (launch.resource_access != ProcessResourceAccess::Observe &&
        launch.resource_access != ProcessResourceAccess::Change)
      throw std::runtime_error(
          "Hands returned an invalid process resource grant");
    std::size_t live = 0;
    for (const auto &[key, record] : owner.records) {
      (void)key;
      std::lock_guard record_lock(record->mutex);
      const auto status =
          disposition(record->data.at("disposition").get<std::string>());
      if (status == ProcessDisposition::Interrupted ||
          status == ProcessDisposition::LaunchUncertain) {
        ++live; // A lost process cannot silently disappear from resource use.
        if (launch.resource_access == ProcessResourceAccess::Change)
          require_resolved_changing_effect(record->data);
      }
      if (record->process) {
        const auto state = record->process->State();
        if (!state.exited || !state.output_closed)
          ++live;
      }
    }
    if (live >= owner.limits.live_sessions)
      throw std::runtime_error("Live process budget is exhausted");
  } catch (const std::exception &error) {
    return owner.close_launch(id, requested, error.what());
  }
  launch.output_path = owner.directory / (id + ".output");
  launch.output_capacity = owner.limits.output_bytes;
  launch.mode = request.mode;
  launch.rows = request.rows;
  launch.columns = request.columns;
  auto record = std::make_shared<Impl::Record>();
  record->owner_scope = request.owner_scope;
  record->data = Json{{"version", 2},
                      {"principal", principal},
                      {"sessionId", id},
                      {"request", requested},
                      {"disposition", "launch_uncertain"},
                      {"process", state_json({})},
                      {"inputs", Json::object()},
                      {"orderedInput", {{"sequence", std::uint64_t{0}}}},
                      {"outputCapacity", owner.limits.output_bytes}};
  record->data["terminalComplete"] = false;
  record->data["runtimeLimitMs"] = launch.runtime_limit.count();
  record->data["resourceAccess"] =
      launch.resource_access == ProcessResourceAccess::Observe ? "observe"
                                                               : "change";
  if (request.mode == ProcessMode::Terminal) {
    record->terminal =
        std::make_shared<RetainedTerminal>(request.rows, request.columns);
    owner.retain_frame(*record);
  }
  owner.records.emplace(id, record);
  owner.persist(*record); // Must complete before the first process effect.
  ProcessSession::OutputObserver observer;
  if (record->terminal) {
    observer = [terminal = record->terminal](std::string_view bytes) {
      std::lock_guard lock(terminal->mutex);
      if (bytes.size() >
          std::numeric_limits<std::uint64_t>::max() - terminal->offset)
        throw std::overflow_error("Terminal output offset overflow");
      terminal->screen.Feed(bytes);
      terminal->offset += bytes.size();
      ++terminal->revision;
      return terminal->screen.TakeOutput();
    };
  }
  try {
    record->process =
        std::make_shared<ProcessSession>(launch, std::move(observer));
    record->data["disposition"] = "live";
    record->dirty = true;
  } catch (const std::exception &error) {
    record->data["error"] = error.what();
    record->dirty = true;
  }
  return owner.observe(*record);
}

OwnedProcessState ProcessSessions::State(const std::string &principal,
                                         const std::string &session_id) {
  const auto record = impl_->get(principal, session_id);
  std::lock_guard guard(record->mutex);
  return impl_->observe(*record);
}
OwnedProcessState ProcessSessions::Wait(const std::string &principal,
                                        const std::string &session_id,
                                        std::chrono::milliseconds timeout) {
  if (timeout.count() < 0 || timeout > impl_->limits.wait_timeout)
    throw std::invalid_argument("Process wait exceeds the observation policy");
  const auto record = impl_->get(principal, session_id);
  std::shared_ptr<ProcessSession> process;
  {
    std::lock_guard guard(record->mutex);
    process = record->process;
  }
  if (process)
    process->Wait(timeout); // Never hold the registry during a wait.
  std::lock_guard guard(record->mutex);
  return impl_->observe(*record);
}
ProcessOutputSlice ProcessSessions::Read(const std::string &principal,
                                         const std::string &session_id,
                                         std::uint64_t cursor,
                                         std::size_t count) {
  if (count > impl_->limits.page_bytes)
    throw std::invalid_argument(
        "Process output page exceeds the transfer policy");
  const auto record = impl_->get(principal, session_id);
  std::lock_guard guard(record->mutex);
  if (record->process)
    return record->process->Read(cursor, count);
  if (!record->data.contains("archive"))
    throw std::runtime_error(
        "Live output cannot be recovered from a crashed ring");
  if (!record->archive) {
    const auto path = impl_->output_path(*record);
    const auto capacity =
        record->data.at("outputCapacity").get<std::uint64_t>();
    const auto bytes =
        TaskFile(impl_->directory, path.filename(), {}).read_bytes(capacity);
    if (digest(bytes) !=
        record->data.at("archive").at("sha256").get<std::string>())
      throw std::runtime_error("Completed process output checksum changed");
    record->archive = std::make_unique<ProcessOutputLog>(
        path, capacity,
        record->data.at("archive").at("end").get<std::uint64_t>());
  }
  return record->archive->Read(cursor, count);
}
bool ProcessSessions::Impl::capture_terminal(Record &record) {
  if (!record.data.at("request").at("terminal").get<bool>())
    throw std::runtime_error("This process has no terminal");
  // Capture state first. An earlier frame must not become complete after a
  // later process poll. Both public forms use this same retained encoding.
  const auto state = observe(record);
  retain_frame(record);
  persist(record);
  if (!record.snapshot)
    throw std::runtime_error("This process has no retained terminal snapshot");
  return (record.process || record.data.at("terminalComplete").get<bool>()) &&
         state.process.observer_error.empty();
}
OwnedTerminalSnapshot ProcessSessions::Terminal(const std::string &principal,
                                                const std::string &session_id) {
  const auto record = impl_->get(principal, session_id);
  std::lock_guard guard(record->mutex);
  const auto current = impl_->capture_terminal(*record);
  auto result = *record->snapshot;
  result.current = current;
  return result;
}
void ProcessSessions::RequireResolvedChangingEffects(
    const std::string &principal) {
  auto &owner = *impl_;
  owner.authenticate(principal);
  std::lock_guard guard(owner.mutex);
  for (const auto &[id, record] : owner.records) {
    (void)id;
    std::lock_guard record_guard(record->mutex);
    require_resolved_changing_effect(record->data);
  }
}
EncodedTerminalSnapshot
ProcessSessions::TerminalEncoded(const std::string &principal,
                                 const std::string &session_id,
                                 std::size_t history_offset) {
  const auto record = impl_->get(principal, session_id);
  std::lock_guard guard(record->mutex);
  const auto current = impl_->capture_terminal(*record);
  const auto process = parse_state(record->data.at("process"));
  EncodedTerminalSnapshot result{
      record->data.at("terminalFrameCbor").get<std::string>(),
      record->snapshot->output_offset, current,
      current && record->process && !process.exited && !process.input_closed &&
          !record->scope_closed};
  if (record->terminal) {
    std::lock_guard terminal_guard(record->terminal->mutex);
    auto &terminal = *record->terminal;
    const bool cached = terminal.revision == record->snapshot_revision;
    result.output_offset = terminal.offset;
    result.history_size = terminal.screen.HistorySize();
    if (cached && record->snapshot->frame.alternate_screen)
      result.history_size = 0;
    result.history_offset = std::min(history_offset, result.history_size);
    if (cached && !result.history_offset)
      return result;
    auto frame = terminal.screen.Frame();
    if (frame.alternate_screen)
      result.history_size = result.history_offset = 0;
    if (result.history_offset) {
      const auto current_cells = std::move(frame.cells);
      frame.cells.clear();
      for (int row = 0; row < frame.rows; ++row) {
        const auto index = result.history_size - result.history_offset + row;
        if (index < result.history_size) {
          auto line = terminal.screen.HistoryLine(index);
          line.resize(frame.columns);
          frame.cells.insert(frame.cells.end(), line.begin(), line.end());
        } else {
          const auto start = current_cells.begin() +
                             (index - result.history_size) * frame.columns;
          frame.cells.insert(frame.cells.end(), start, start + frame.columns);
        }
      }
      frame.cursor_visible = false;
      frame.mouse_tracking = false;
    }
    result.cbor_base64 =
        detail::encode_terminal_snapshot(frame, terminal.offset);
  }
  return result;
}
ProcessInputReceipt ProcessSessions::Impl::write(
    const std::shared_ptr<Record> &record, const std::string &operation_id,
    const std::string &fingerprint, const std::function<std::string()> &prepare,
    std::chrono::milliseconds timeout, std::uint64_t sequence) {
  identifier(operation_id);
  if (timeout.count() < 0 || timeout > limits.input_timeout)
    throw std::invalid_argument("Process input exceeds the execution policy");
  std::shared_ptr<ProcessSession> process;
  {
    std::lock_guard guard(record->mutex);
    auto &inputs = record->data.at("inputs");
    auto &ordered = record->data.at("orderedInput");
    const auto prior = ordered.at("sequence").get<std::uint64_t>();
    if (sequence &&
        (sequence < prior || (sequence > prior && sequence - prior != 1)))
      throw std::runtime_error(
          "Input sequence is stale or out of order; observe the input cursor");
    const bool repeated =
        sequence ? sequence == prior : inputs.contains(operation_id);
    if (repeated) {
      const auto &saved =
          sequence ? ordered.at("receipt") : inputs.at(operation_id);
      if (saved.at("fingerprint") != fingerprint)
        throw std::runtime_error(
            "Process input ID was reused with another intent");
      persist(*record);
      return {operation_id, saved.at("written").get<std::size_t>(),
              saved.at("finished").get<bool>(),
              saved.value("error", std::string{})};
    }
    if (prior && !ordered.at("receipt").at("finished").get<bool>())
      throw std::runtime_error(
          "Uncertain ordered input must be observed before another input");
    for (const auto &saved : inputs)
      if (!saved.at("finished").get<bool>())
        throw std::runtime_error("Uncertain process input must be observed "
                                 "before another input operation");
    process = attached(*record);
    if (!sequence && inputs.size() >= limits.input_receipts)
      throw std::runtime_error("Process input receipt storage is full");
    const Json intent{{"fingerprint", fingerprint},
                      {"written", std::uint64_t{0}},
                      {"finished", false}};
    if (sequence)
      ordered = {{"sequence", sequence}, {"receipt", intent}};
    else
      inputs[operation_id] = intent;
    record->dirty = true;
    persist(*record);
  }
  ProcessInputReceipt receipt{operation_id, 0, false, {}};
  std::string bytes;
  try {
    if (record->scope_closed)
      throw std::runtime_error(
          "The process owner scope is closed for new input");
    bytes = prepare();
    if (bytes.size() > limits.page_bytes)
      throw std::invalid_argument(
          "Encoded input exceeds the execution page policy");
  } catch (const std::exception &error) {
    // Encoding failed before native input. This ID is closed without delivery.
    receipt.finished = true;
    receipt.error = error.what();
  }
  if (!receipt.finished) {
    try {
      // Do not hold the record lock during native input. Stop and observation
      // must remain available when the process does not consume its stdin.
      receipt.bytes_written = process->Write(bytes, timeout);
      receipt.finished = true;
    } catch (const std::exception &error) {
      // A prefix can have reached stdin. A lost reply cannot repeat this ID.
      receipt.error = error.what();
    }
  }
  std::lock_guard guard(record->mutex);
  auto &saved = sequence ? record->data.at("orderedInput").at("receipt")
                         : record->data.at("inputs").at(operation_id);
  saved["written"] = receipt.bytes_written;
  saved["finished"] = receipt.finished;
  saved["error"] = receipt.error;
  record->dirty = true;
  persist(*record);
  return receipt;
}
ProcessInputReceipt ProcessSessions::Write(const std::string &principal,
                                           const std::string &session_id,
                                           const std::string &operation_id,
                                           std::string_view bytes,
                                           std::chrono::milliseconds timeout) {
  if (operation_id.starts_with("terminal-sequence-"))
    throw std::invalid_argument(
        "This input ID is reserved for the ordered terminal stream");
  if (bytes.size() > impl_->limits.page_bytes)
    throw std::invalid_argument("Process input exceeds the execution policy");
  return impl_->write(
      impl_->get(principal, session_id), operation_id,
      digest(Json::array({"bytes", encode_binary_base64(bytes)}).dump()),
      [&] { return std::string(bytes); }, timeout);
}
ProcessInputReceipt ProcessSessions::AbandonWrite(
    const std::string &principal, const std::string &session_id,
    const std::string &operation_id, std::string_view bytes) {
  identifier(operation_id);
  if (operation_id.starts_with("terminal-sequence-") ||
      bytes.size() > impl_->limits.page_bytes)
    throw std::invalid_argument("Invalid raw process input identity or size");
  const auto record = impl_->get(principal, session_id);
  const auto fingerprint =
      digest(Json::array({"bytes", encode_binary_base64(bytes)}).dump());
  std::lock_guard guard(record->mutex);
  auto &inputs = record->data.at("inputs");
  if (inputs.contains(operation_id)) {
    const auto &saved = inputs.at(operation_id);
    if (saved.at("fingerprint") != fingerprint)
      throw std::runtime_error(
          "Process input ID was reused with another intent");
    impl_->persist(*record);
    return {operation_id, saved.at("written").get<std::size_t>(),
            saved.at("finished").get<bool>(),
            saved.value("error", std::string{})};
  }
  if (inputs.size() >= impl_->limits.input_receipts)
    throw std::runtime_error("Process input receipt storage is full");
  const std::string reason = "Input identity closed before delivery";
  inputs[operation_id] = {{"fingerprint", fingerprint},
                          {"written", std::uint64_t{0}},
                          {"finished", true},
                          {"error", reason}};
  record->dirty = true;
  impl_->persist(*record);
  return {operation_id, 0, true, reason};
}
ProcessInputReceipt ProcessSessions::WriteTerminal(
    const std::string &principal, const std::string &session_id,
    const std::string &operation_id, const TerminalInput &input,
    std::chrono::milliseconds timeout) {
  if (operation_id.starts_with("terminal-sequence-"))
    throw std::invalid_argument(
        "This input ID is reserved for the ordered terminal stream");
  return impl_->write_terminal(impl_->get(principal, session_id), operation_id,
                               input, timeout);
}
ProcessInputReceipt ProcessSessions::Impl::write_terminal(
    const std::shared_ptr<Record> &record, const std::string &operation_id,
    const TerminalInput &input, std::chrono::milliseconds timeout,
    std::uint64_t sequence) {
  const auto intent = terminal_input_json(input);
  const auto checked = parse_terminal_input(intent);
  if (intent.dump().size() > limits.page_bytes)
    throw std::invalid_argument("Terminal input exceeds the execution policy");
  return write(
      record, operation_id, digest(Json::array({"terminal", intent}).dump()),
      [terminal = record->terminal, checked] {
        if (!terminal)
          throw std::runtime_error("This process has no attached terminal");
        std::lock_guard guard(terminal->mutex);
        return encode_terminal_input(terminal->screen, checked);
      },
      timeout, sequence);
}
ProcessInputReceipt ProcessSessions::WriteTerminalOrdered(
    const std::string &principal, const std::string &session_id,
    std::uint64_t sequence, const TerminalInput &input,
    std::chrono::milliseconds timeout) {
  if (!sequence)
    throw std::invalid_argument(
        "Ordered terminal input starts at sequence one");
  return impl_->write_terminal(impl_->get(principal, session_id),
                               "terminal-sequence-" + std::to_string(sequence),
                               input, timeout, sequence);
}
ProcessInputCursor ProcessSessions::InputCursor(const std::string &principal,
                                                const std::string &session_id) {
  const auto record = impl_->get(principal, session_id);
  std::lock_guard guard(record->mutex);
  impl_->persist(*record);
  const auto &ordered = record->data.at("orderedInput");
  ProcessInputCursor cursor{ordered.at("sequence").get<std::uint64_t>(), {}};
  if (cursor.sequence) {
    const auto &receipt = ordered.at("receipt");
    cursor.receipt = ProcessInputReceipt{
        "terminal-sequence-" + std::to_string(cursor.sequence),
        receipt.at("written").get<std::size_t>(),
        receipt.at("finished").get<bool>(),
        receipt.value("error", std::string{})};
  }
  return cursor;
}
void ProcessSessions::Resize(const std::string &principal,
                             const std::string &session_id, unsigned short rows,
                             unsigned short columns) {
  dimensions(rows, columns, impl_->limits);
  const auto record = impl_->get(principal, session_id);
  std::lock_guard guard(record->mutex);
  if (!record->terminal)
    throw std::runtime_error("This process has no attached terminal");
  std::lock_guard screen_lock(record->terminal->mutex);
  impl_->attached(*record)->Resize(rows, columns);
  record->terminal->screen.Resize(rows, columns);
  ++record->terminal->revision;
}
void ProcessSessions::CloseInput(const std::string &principal,
                                 const std::string &session_id) {
  const auto record = impl_->get(principal, session_id);
  std::lock_guard guard(record->mutex);
  impl_->attached(*record)->CloseInput();
  impl_->observe(*record);
}
OwnedProcessState ProcessSessions::Stop(const std::string &principal,
                                        const std::string &session_id) {
  const auto record = impl_->get(principal, session_id);
  std::lock_guard guard(record->mutex);
  if (!record->process) {
    const auto known =
        disposition(record->data.at("disposition").get<std::string>());
    if (known == ProcessDisposition::Finished ||
        known == ProcessDisposition::NotStarted)
      return impl_->observe(*record);
  }
  impl_->attached(*record)->Terminate();
  return impl_->observe(*record);
}
ProcessScopeStop ProcessSessions::StopScope(const std::string &principal,
                                            const std::string &owner_scope) {
  auto &owner = *impl_;
  owner.authenticate(principal);
  identifier(owner_scope);
  ProcessScopeStop result;
  std::vector<std::pair<std::string, std::shared_ptr<Impl::Record>>> selected;
  {
    std::lock_guard registry(owner.mutex);
    for (const auto &[id, record] : owner.records)
      if (record->owner_scope == owner_scope) {
        record->scope_closed = true;
        selected.emplace_back(id, record);
      }
    if (owner.retained_closed_scopes.contains(owner_scope)) {
      result.revocation_retained = true;
    } else if (owner.closed_scopes.contains(owner_scope) ||
               owner.closed_scopes.size() < owner.limits.records) {
      // Retain before signalling. Start holds the same registry lock, so a
      // delayed launch is either included above or refused under this marker.
      owner.closed_scopes.insert(owner_scope);
      try {
        const Json closed{{"schema", "naim.process-scope-close.v1"},
                          {"principal", principal},
                          {"ownerScope", owner_scope}};
        const auto bytes = closed.dump();
        if (bytes.size() > 4096)
          throw std::length_error(
              "Process scope closure exceeds its storage policy");
        TaskFile::write(owner.directory,
                        "scope-" + digest(owner_scope) + ".scope-closed", bytes,
                        {});
        owner.retained_closed_scopes.insert(owner_scope);
        result.revocation_retained = true;
      } catch (...) {
        // Keep current-memory refusal and stop every known process even if
        // the journal is unavailable. Report that restart protection is
        // pending.
        result.error = "Process scope closure could not be retained";
      }
    } else {
      result.error = "Process scope closure storage is full";
    }
  }
  std::set<std::string> unresolved;
  // Signal every attached process before any output archive or journal read.
  // Slow or failed diagnostics must not postpone a sibling's termination.
  for (const auto &[id, record] : selected) {
    try {
      std::lock_guard guard(record->mutex);
      if (record->process)
        record->process->Terminate();
      else {
        const auto known =
            disposition(record->data.at("disposition").get<std::string>());
        if (known != ProcessDisposition::Finished &&
            known != ProcessDisposition::NotStarted)
          unresolved.insert(id);
      }
    } catch (...) {
      unresolved.insert(id);
    }
  }
  for (const auto &[id, record] : selected) {
    try {
      std::lock_guard guard(record->mutex);
      result.sessions.push_back(owner.observe(*record));
    } catch (...) {
      unresolved.insert(id);
    }
  }
  result.unresolved_sessions.assign(unresolved.begin(), unresolved.end());
  return result;
}
OwnedProcessState ProcessSessions::Reconcile(const std::string &principal,
                                             const std::string &session_id) {
  const auto record = impl_->get(principal, session_id);
  std::lock_guard guard(record->mutex);
  if (record->process)
    return impl_->observe(*record);
  const auto status =
      disposition(record->data.at("disposition").get<std::string>());
  if (status == ProcessDisposition::Finished ||
      status == ProcessDisposition::NotStarted)
    return impl_->observe(*record);
  if (!impl_->inspector)
    throw std::runtime_error(
        "This owner has no Hands process inspection service");
  const auto inspection =
      impl_->inspector(session_id, parse_request(record->data.at("request")));
  if (inspection.effect == ProcessInspectionEffect::Unknown)
    return impl_->observe(*record);
  if (inspection.evidence.empty() ||
      (inspection.effect == ProcessInspectionEffect::Finished &&
       (!inspection.process.exited || !inspection.process.output_closed)))
    throw std::runtime_error("Hands inspection has no terminal process proof");
  record->data["disposition"] =
      inspection.effect == ProcessInspectionEffect::Finished ? "finished"
                                                             : "not_started";
  record->data["process"] = state_json(inspection.process);
  record->data["inspectionEvidence"] = inspection.evidence;
  record->data["terminalComplete"] = false;
  record->data.erase("error");
  record->dirty = true;
  return impl_->observe(*record);
}
std::vector<OwnedProcessState>
ProcessSessions::List(const std::string &principal) {
  impl_->authenticate(principal);
  std::vector<std::shared_ptr<Impl::Record>> records;
  {
    std::lock_guard registry(impl_->mutex);
    for (const auto &[id, record] : impl_->records) {
      (void)id;
      records.push_back(record);
    }
  }
  std::vector<OwnedProcessState> result;
  for (const auto &record : records) {
    std::lock_guard guard(record->mutex);
    result.push_back(impl_->observe(*record));
  }
  return result;
}
const ProcessSessionLimits &ProcessSessions::Limits() const {
  return impl_->limits;
}
} // namespace naim::execution
