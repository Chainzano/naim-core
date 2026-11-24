#include "naim/execution/detail/path_codec.h"
#include "naim/execution/detail/windows_support.h"
#include "naim/execution/local_hands.h"
#include "naim/execution/workspace_file_protocol.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <boost/asio/post.hpp>
#include <boost/asio/thread_pool.hpp>
#include <cwctype>
#include <future>
#include <limits>
#include <mutex>
#include <thread>

namespace naim::execution {
namespace {
namespace win = detail::windows;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
void bound(std::size_t size, std::size_t limit) {
  if (!size || size > limit || size > UINT32_MAX)
    throw std::runtime_error("The execution frame exceeds its byte limit");
}
std::string binding(std::string value) {
  if (value.empty() || value.size() > 128 ||
      value.find('\0') != std::string::npos)
    throw std::invalid_argument(
        "The execution channel needs an exact task binding");
  return value;
}
std::string identity(std::uint64_t uid) {
  if (uid)
    throw std::invalid_argument(
        "Windows execution identity requires a SID, not a POSIX UID");
  return win::current_user_sid();
}
void verify_token(HANDLE token, const std::string &expected) {
  DWORD app_container = 0, size = sizeof(app_container), session = 0;
  if (!GetTokenInformation(token, TokenIsAppContainer, &app_container, size,
                           &size) ||
      app_container || win::token_user_sid(token) != expected)
    throw std::runtime_error(
        "The execution peer has another identity or is an AppContainer");
  size = sizeof(session);
  DWORD own_session = 0;
  if (!GetTokenInformation(token, TokenSessionId, &session, size, &size) ||
      !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) ||
      session != own_session)
    throw std::runtime_error("The execution peer has another Windows session");
}
void verify_client(HANDLE pipe, const std::string &expected) {
  if (!ImpersonateNamedPipeClient(pipe))
    win::fail("The execution client could not be authenticated");
  struct Revert {
    ~Revert() { RevertToSelf(); }
  } revert;
  HANDLE raw = nullptr;
  if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw))
    win::fail("The execution client token is unavailable");
  win::Handle token(raw);
  verify_token(token.get(), expected);
}
void verify_server(HANDLE pipe, const std::string &expected) {
  ULONG pid = 0;
  if (!GetNamedPipeServerProcessId(pipe, &pid))
    win::fail("The execution server identity is unavailable");
  win::Handle process(
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
  HANDLE raw = nullptr;
  if (!process || !OpenProcessToken(process.get(), TOKEN_QUERY, &raw))
    win::fail("The execution server token is unavailable");
  win::Handle token(raw);
  verify_token(token.get(), expected);
}
std::wstring pipe_name(const std::filesystem::path &endpoint) {
  if (!endpoint.is_absolute() || endpoint != endpoint.lexically_normal() ||
      endpoint.native().find(L'\0') != std::wstring::npos ||
      endpoint.filename().empty())
    throw std::invalid_argument(
        "The execution endpoint needs an absolute normal path");
  auto parent = win::open_directory(endpoint.parent_path());
  win::require_private(parent.get());
  auto path = endpoint.native();
  std::transform(path.begin(), path.end(), path.begin(), [](wchar_t character) {
    return static_cast<wchar_t>(towlower(character));
  });
  return L"\\\\.\\pipe\\naim-execution-" + win::wide(win::current_user_sid()) +
         L"-" + win::wide(workspace_file_content_sha256(win::utf8(path)));
}
// Waits for the event without a polling period. A stop request or the
// deadline ends the wait. Returns true only when the event is signaled.
bool wait_signal(HANDLE event, std::stop_token stop,
                 Clock::time_point deadline) {
  win::Handle cancel(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!cancel)
    win::fail("The execution cancel event is unavailable");
  const std::stop_callback callback(stop, [&] { SetEvent(cancel.get()); });
  DWORD timeout = INFINITE;
  if (deadline != Clock::time_point::max()) {
    const auto remaining =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
    timeout = static_cast<DWORD>(
        std::clamp<std::int64_t>(remaining.count(), 0, INFINITE - 1));
  }
  const std::array<HANDLE, 2> handles{event, cancel.get()};
  return WaitForMultipleObjects(static_cast<DWORD>(handles.size()),
                                handles.data(), FALSE,
                                timeout) == WAIT_OBJECT_0;
}
void transfer(HANDLE pipe, char *data, std::size_t size, bool write,
              Clock::time_point deadline, std::stop_token stop) {
  win::Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!event)
    win::fail("The execution channel event is unavailable");
  while (size) {
    if (stop.stop_requested() || Clock::now() >= deadline)
      throw std::runtime_error("The execution observation stopped or expired; "
                               "the effect is not retried");
    OVERLAPPED operation{};
    operation.hEvent = event.get();
    ResetEvent(event.get());
    DWORD count = 0;
    const auto chunk = static_cast<DWORD>(std::min<std::size_t>(size, 65536));
    const auto ready = write ? WriteFile(pipe, data, chunk, &count, &operation)
                             : ReadFile(pipe, data, chunk, &count, &operation);
    if (!ready) {
      if (GetLastError() != ERROR_IO_PENDING)
        win::fail("The execution channel failed; the effect is not retried");
      wait_signal(event.get(), stop, deadline);
      const bool cancelled = stop.stop_requested() || Clock::now() >= deadline;
      if (cancelled)
        CancelIoEx(pipe, &operation);
      const auto completed =
          GetOverlappedResult(pipe, &operation, &count, TRUE);
      if (cancelled)
        throw std::runtime_error("The execution observation stopped or "
                                 "expired; the effect is not retried");
      if (!completed)
        win::fail("The execution channel completion failed; the effect is not "
                  "retried");
    }
    if (!count)
      throw std::runtime_error(
          "The execution channel closed; the effect is not retried");
    data += count;
    size -= count;
  }
}
void send(HANDLE pipe, std::string payload, std::size_t limit,
          Clock::time_point deadline, std::stop_token stop) {
  bound(payload.size(), limit);
  std::array<char, 4> head{};
  for (std::size_t index = 0; index < 4; ++index)
    head[index] = static_cast<char>(payload.size() >> (24 - index * 8));
  transfer(pipe, head.data(), head.size(), true, deadline, stop);
  transfer(pipe, payload.data(), payload.size(), true, deadline, stop);
}
Json receive(HANDLE pipe, std::size_t limit, Clock::time_point deadline,
             std::stop_token stop) {
  std::array<char, 4> head{};
  transfer(pipe, head.data(), head.size(), false, deadline, stop);
  std::size_t size = 0;
  for (const auto byte : head)
    size = (size << 8) | static_cast<unsigned char>(byte);
  bound(size, limit);
  std::string payload(size, '\0');
  transfer(pipe, payload.data(), payload.size(), false, deadline, stop);
  return Json::parse(payload, [](int depth, Json::parse_event_t, Json &) {
    if (depth > 128)
      throw std::invalid_argument(
          "The execution JSON exceeds its nesting limit");
    return true;
  });
}
} // namespace
struct LocalHandsServer::Impl {
  std::wstring name;
  std::string sid, binding_id;
  Dispatch dispatch;
  LocalHandsLimits limits;
  boost::asio::thread_pool workers, blocking_workers;
  struct Connection {
    win::Handle pipe;
    std::atomic<bool> complete{false};
    std::jthread thread;
  };
  std::vector<std::unique_ptr<Connection>> connections;
  std::jthread acceptor;
  win::Handle first;
  Impl(std::filesystem::path endpoint, std::string user, std::string channel,
       Dispatch handler, LocalHandsLimits policy)
      : name(pipe_name(endpoint)), sid(std::move(user)),
        binding_id(binding(std::move(channel))), dispatch(std::move(handler)),
        limits(policy), workers(policy.workers),
        blocking_workers(policy.blocking_workers) {
    if (sid != win::current_user_sid() || !dispatch || !limits.workers ||
        limits.workers > 64 || !limits.blocking_workers ||
        limits.blocking_workers > 64 || !limits.connections ||
        limits.connections > 128 || limits.frame_timeout.count() <= 0)
      throw std::invalid_argument("Invalid Windows execution server policy");
    bound(limits.frame_bytes, 64 * 1024 * 1024);
    first = create(true);
    acceptor = std::jthread([this](std::stop_token stop) { accept(stop); });
  }
  ~Impl() {
    acceptor.request_stop();
    if (acceptor.joinable())
      acceptor.join();
    for (auto &connection : connections)
      connection->thread.request_stop();
    for (auto &connection : connections)
      if (connection->thread.joinable())
        connection->thread.join();
    workers.join();
    blocking_workers.join();
  }
  win::Handle create(bool initial) {
    win::PrivateSecurity security;
    win::Handle pipe(
        CreateNamedPipeW(name.c_str(),
                         PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
                             (initial ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                             PIPE_REJECT_REMOTE_CLIENTS,
                         static_cast<DWORD>(limits.connections + 1), 65536,
                         65536, 0, security.attributes()));
    if (!pipe)
      win::fail("The execution endpoint already exists or cannot be created");
    return pipe;
  }
  void serve(Connection &connection, std::stop_token stop) noexcept {
    try {
      while (!stop.stop_requested()) {
        const auto request = receive(connection.pipe.get(), limits.frame_bytes,
                                     Clock::now() + limits.frame_timeout, stop);
        verify_client(connection.pipe.get(), sid);
        if (limits.client_process) {
          ULONG client = 0;
          if (!GetNamedPipeClientProcessId(connection.pipe.get(), &client))
            win::fail("The execution client process is unavailable");
          limits.client_process(client);
        }
        if (!request.is_object() || request.size() != 4 ||
            request.at("bindingId") != binding_id ||
            !request.at("argument").is_object())
          throw std::invalid_argument("Invalid execution envelope");
        const auto id = request.at("requestId").get<std::string>();
        const auto operation = request.at("operation").get<std::string>();
        if (id.empty() || id.size() > 128 || operation.empty() ||
            operation.size() > 128 || id.find('\0') != std::string::npos ||
            operation.find('\0') != std::string::npos)
          throw std::invalid_argument("Invalid execution request identity");
        auto result = std::make_shared<std::promise<Json>>();
        auto ready = result->get_future();
        const bool blocking = operation == "process_wait" ||
                              operation == "process_write" ||
                              operation == "process_terminal_input" ||
                              operation == "process_terminal_ordered_input";
        boost::asio::post(
            blocking ? blocking_workers : workers,
            [this, result, id, operation, argument = request.at("argument")] {
              Json response{{"requestId", id}, {"bindingId", binding_id}};
              try {
                response["result"] = dispatch(operation, argument);
              } catch (const std::exception &error) {
                response["error"] = {{"code", "operation_failed"},
                                     {"message", error.what()}};
              } catch (...) {
                response["error"] = {{"code", "operation_failed"},
                                     {"message", "The execution owner failed"}};
              }
              result->set_value(std::move(response));
            });
        while (ready.wait_for(10ms) != std::future_status::ready)
          if (stop.stop_requested()) {
            connection.complete = true;
            return;
          }
        send(connection.pipe.get(), ready.get().dump(), limits.frame_bytes,
             Clock::now() + limits.frame_timeout, stop);
      }
    } catch (const std::exception &) {
    }
    DisconnectNamedPipe(connection.pipe.get());
    connection.complete = true;
  }
  void accept(std::stop_token stop) noexcept {
    try {
      auto pipe = std::move(first);
      while (!stop.stop_requested()) {
        for (auto item = connections.begin(); item != connections.end();) {
          if ((*item)->complete)
            item = connections.erase(item);
          else
            ++item;
        }
        if (connections.size() >= limits.connections) {
          std::this_thread::sleep_for(10ms);
          continue;
        }
        win::Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!event)
          win::fail("The execution accept event is unavailable");
        OVERLAPPED operation{};
        operation.hEvent = event.get();
        if (!ConnectNamedPipe(pipe.get(), &operation)) {
          const auto error = GetLastError();
          if (error == ERROR_IO_PENDING) {
            wait_signal(event.get(), stop, Clock::time_point::max());
            if (stop.stop_requested())
              CancelIoEx(pipe.get(), &operation);
            DWORD ignored = 0;
            if (!GetOverlappedResult(pipe.get(), &operation, &ignored, TRUE)) {
              if (stop.stop_requested())
                break;
              win::fail("The execution connection could not be accepted");
            }
          } else if (error != ERROR_PIPE_CONNECTED)
            win::fail("The execution connection failed", error);
        }
        auto next = create(
            false); // Keep the namespace owned before releasing this instance.
        auto connection = std::make_unique<Connection>();
        connection->pipe = std::move(pipe);
        auto *current = connection.get();
        connection->thread =
            std::jthread([this, current](std::stop_token cancellation) {
              serve(*current, cancellation);
            });
        connections.push_back(std::move(connection));
        pipe = std::move(next);
      }
    } catch (const std::exception &) {
      // Existing requests keep their owners. New calls fail without a retry.
    }
  }
};
LocalHandsServer::LocalHandsServer(std::filesystem::path endpoint,
                                   std::uint64_t uid, std::string binding_id,
                                   Dispatch dispatch, LocalHandsLimits limits)
    : LocalHandsServer(std::move(endpoint), identity(uid),
                       std::move(binding_id), std::move(dispatch), limits) {}
LocalHandsServer::LocalHandsServer(std::filesystem::path endpoint,
                                   std::string sid, std::string binding_id,
                                   Dispatch dispatch, LocalHandsLimits limits)
    : impl_(std::make_unique<Impl>(std::move(endpoint), std::move(sid),
                                   std::move(binding_id), std::move(dispatch),
                                   limits)) {}
LocalHandsServer::~LocalHandsServer() = default;
LocalHandsClient::LocalHandsClient(std::filesystem::path endpoint,
                                   std::uint64_t uid, std::string binding_id,
                                   std::size_t frame_bytes)
    : LocalHandsClient(std::move(endpoint), identity(uid),
                       std::move(binding_id), frame_bytes) {}
LocalHandsClient::LocalHandsClient(std::filesystem::path endpoint,
                                   std::string sid, std::string binding_id,
                                   std::size_t frame_bytes)
    : endpoint_(std::move(endpoint)), hands_uid_(0),
      binding_id_(binding(std::move(binding_id))), frame_bytes_(frame_bytes),
      hands_sid_(std::move(sid)) {
  if (hands_sid_ != win::current_user_sid())
    throw std::invalid_argument(
        "The Windows owner must belong to the current user");
  bound(frame_bytes_, 64 * 1024 * 1024);
  (void)pipe_name(endpoint_);
}
Json LocalHandsClient::Call(const std::string &operation, const Json &request,
                            std::chrono::milliseconds timeout,
                            std::stop_token stop) const {
  if (timeout.count() <= 0 || operation.empty() || operation.size() > 128 ||
      operation.find('\0') != std::string::npos || !request.is_object())
    throw std::invalid_argument("Invalid bounded execution request");
  const auto deadline = Clock::now() + timeout;
  const auto name = pipe_name(endpoint_);
  win::Handle pipe;
  for (;;) {
    if (stop.stop_requested() || Clock::now() >= deadline)
      throw std::runtime_error("The execution observation stopped or expired");
    pipe.reset(CreateFileW(
        name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
        nullptr));
    if (pipe)
      break;
    if (GetLastError() != ERROR_PIPE_BUSY)
      win::fail("The execution owner is unavailable");
    WaitNamedPipeW(name.c_str(), 10);
  }
  verify_server(pipe.get(), hands_sid_);
  const auto id = win::nonce();
  send(pipe.get(),
       Json{{"requestId", id},
            {"bindingId", binding_id_},
            {"operation", operation},
            {"argument", request}}
           .dump(),
       frame_bytes_, deadline, stop);
  auto response = receive(pipe.get(), frame_bytes_, deadline, stop);
  if (!response.is_object() || response.size() != 3 ||
      response.at("requestId") != id ||
      response.at("bindingId") != binding_id_ ||
      (response.contains("result") == response.contains("error")))
    throw std::runtime_error("The execution response has another identity");
  if (response.contains("error"))
    throw std::runtime_error(
        response.at("error").at("message").get<std::string>());
  return std::move(response.at("result"));
}
} // namespace naim::execution
