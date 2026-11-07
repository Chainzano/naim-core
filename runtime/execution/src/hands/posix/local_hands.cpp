#include "naim/execution/local_hands.h"

#include <algorithm>
#include <array>
#include <boost/asio.hpp>
#include <future>
#include <limits>
#include <map>
#include <openssl/rand.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace naim::execution {
namespace {
namespace asio = boost::asio;
using Socket = asio::local::stream_protocol::socket;
using Error = boost::system::error_code;
using Clock = std::chrono::steady_clock;
std::uint64_t peer_uid(Socket &socket) {
#if defined(__linux__)
  ucred credentials{};
  socklen_t size = sizeof(credentials);
  if (::getsockopt(socket.native_handle(), SOL_SOCKET, SO_PEERCRED,
                   &credentials, &size) != 0 ||
      size != sizeof(credentials))
    throw std::runtime_error("Cannot verify the local execution peer");
  return credentials.uid;
#elif defined(__APPLE__) || defined(__FreeBSD__)
  uid_t user;
  gid_t group;
  if (::getpeereid(socket.native_handle(), &user, &group) != 0)
    throw std::runtime_error("Cannot verify the local execution peer");
  return user;
#else
  (void)socket;
  throw std::runtime_error("Local execution peer verification is unavailable");
#endif
}
void endpoint_path(const std::filesystem::path &endpoint, std::uint64_t owner) {
  if (!endpoint.is_absolute() || endpoint != endpoint.lexically_normal() ||
      endpoint.native().find('\0') != std::string::npos ||
      std::filesystem::canonical(endpoint.parent_path()) !=
          endpoint.parent_path())
    throw std::invalid_argument(
        "The execution endpoint requires a real absolute folder");
  struct stat metadata{};
  if (::lstat(endpoint.parent_path().c_str(), &metadata) != 0 ||
      !S_ISDIR(metadata.st_mode) || metadata.st_uid != owner ||
      (metadata.st_mode & 0077) != 0)
    throw std::invalid_argument(
        "The execution endpoint requires a private owner folder");
  // The maintained endpoint type checks the platform's Unix path size.
  (void)asio::local::stream_protocol::endpoint(endpoint.string());
}
std::array<unsigned char, 4> header(std::size_t size) {
  return {static_cast<unsigned char>(size >> 24),
          static_cast<unsigned char>(size >> 16),
          static_cast<unsigned char>(size >> 8),
          static_cast<unsigned char>(size)};
}
std::size_t size_of(const std::array<unsigned char, 4> &bytes) {
  return (std::size_t(bytes[0]) << 24) | (std::size_t(bytes[1]) << 16) |
         (std::size_t(bytes[2]) << 8) | bytes[3];
}
void frame_bound(std::size_t size, std::size_t limit) {
  if (!size || size > limit || size > std::numeric_limits<std::uint32_t>::max())
    throw std::runtime_error(
        "The local execution frame exceeds its byte limit");
}
std::string request_id() {
  std::array<unsigned char, 16> bytes{};
  if (RAND_bytes(bytes.data(), bytes.size()) != 1)
    throw std::runtime_error("A local execution request ID is unavailable");
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  for (const auto value : bytes) {
    result += hex[value >> 4];
    result += hex[value & 15];
  }
  return result;
}
bool blocking(std::string_view operation) {
  return operation == "process_wait" || operation == "process_write" ||
         operation == "process_terminal_input" ||
         operation == "process_terminal_ordered_input";
}
LocalHandsLimits checked_limits(LocalHandsLimits limits) {
  if (!limits.workers || limits.workers > 64 || !limits.blocking_workers ||
      limits.blocking_workers > 64 || !limits.connections ||
      limits.connections > 1024 || limits.frame_timeout.count() <= 0)
    throw std::invalid_argument("Invalid local execution server policy");
  frame_bound(limits.frame_bytes, 64 * 1024 * 1024);
  return limits;
}
Json parse_frame(const std::string &bytes) {
  return Json::parse(bytes, [](int depth, Json::parse_event_t, Json &) {
    if (depth > 128)
      throw std::invalid_argument(
          "Local execution JSON nesting exceeds its limit");
    return true;
  });
}
std::string checked_binding(std::string binding) {
  if (binding.empty() || binding.size() > 128 ||
      binding.find('\0') != std::string::npos)
    throw std::invalid_argument(
        "The local execution channel requires a task binding");
  return binding;
}
} // namespace

struct LocalHandsServer::Impl {
  struct Connection;
  std::filesystem::path endpoint;
  std::uint64_t head_uid;
  std::string binding_id;
  Dispatch dispatch;
  LocalHandsLimits limits;
  asio::io_context io;
  asio::executor_work_guard<asio::io_context::executor_type> keep_alive{
      io.get_executor()};
  asio::local::stream_protocol::acceptor acceptor{io};
  asio::thread_pool workers, blocking_workers;
  std::map<Connection *, std::shared_ptr<Connection>> connections;
  std::thread thread;
  dev_t device{};
  ino_t inode{};
  bool stopping = false;

  struct Connection : std::enable_shared_from_this<Connection> {
    Impl &server;
    Socket socket;
    asio::steady_timer timer;
    std::array<unsigned char, 4> head{};
    std::string input, output;
    explicit Connection(Impl &owner)
        : server(owner), socket(owner.io), timer(owner.io) {}
    void Close() {
      const auto retained = shared_from_this();
      Error ignored;
      timer.cancel();
      socket.close(ignored);
      server.connections.erase(this);
    }
    void Deadline() {
      timer.expires_after(server.limits.frame_timeout);
      timer.async_wait([self = shared_from_this()](Error error) {
        if (!error)
          self->Close();
      });
    }
    void Read() {
      if (server.stopping || !socket.is_open())
        return Close();
      Deadline();
      asio::async_read(socket, asio::buffer(head),
                       [self = shared_from_this()](Error error, std::size_t) {
                         if (error)
                           return self->Close();
                         try {
                           const auto size = size_of(self->head);
                           frame_bound(size, self->server.limits.frame_bytes);
                           self->input.resize(size);
                         } catch (const std::exception &) {
                           return self->Close();
                         }
                         asio::async_read(
                             self->socket, asio::buffer(self->input),
                             [self](Error body_error, std::size_t) {
                               if (body_error)
                                 return self->Close();
                               self->timer.cancel();
                               self->DispatchRequest();
                             });
                       });
    }
    void DispatchRequest() {
      if (server.stopping || !socket.is_open())
        return Close();
      std::string id, operation;
      Json request;
      try {
        request = parse_frame(input);
        if (!request.is_object() || request.size() != 4 ||
            request.at("bindingId") != server.binding_id ||
            !request.contains("argument"))
          throw std::invalid_argument("Invalid local execution envelope");
        id = request.at("requestId").get<std::string>();
        operation = request.at("operation").get<std::string>();
        if (id.empty() || id.size() > 128 || operation.empty() ||
            operation.size() > 128 || id.find('\0') != std::string::npos ||
            operation.find('\0') != std::string::npos ||
            !request.at("argument").is_object())
          throw std::invalid_argument("Invalid local execution envelope");
      } catch (const std::exception &) {
        return Close();
      }
      auto &pool =
          blocking(operation) ? server.blocking_workers : server.workers;
      asio::post(pool, [self = shared_from_this(), id = std::move(id),
                        operation = std::move(operation),
                        request = std::move(request)] {
        Json response{{"requestId", id},
                      {"bindingId", self->server.binding_id}};
        try {
          response["result"] =
              self->server.dispatch(operation, request.at("argument"));
        } catch (const std::exception &error) {
          response["error"] = {{"code", "operation_failed"},
                               {"message", error.what()}};
        } catch (...) {
          response["error"] = {{"code", "operation_failed"},
                               {"message", "The execution owner failed"}};
        }
        asio::post(self->server.io, [self, response = std::move(response)] {
          if (self->server.stopping || !self->socket.is_open())
            return self->Close();
          try {
            self->output = response.dump();
            frame_bound(self->output.size(), self->server.limits.frame_bytes);
          } catch (const std::exception &) {
            return self->Close();
          }
          self->head = header(self->output.size());
          const std::array<asio::const_buffer, 2> buffers{
              asio::buffer(self->head), asio::buffer(self->output)};
          self->Deadline();
          asio::async_write(self->socket, buffers,
                            [self](Error error, std::size_t) {
                              self->timer.cancel();
                              if (error)
                                return self->Close();
                              self->input.clear();
                              self->output.clear();
                              self->Read();
                            });
        });
      });
    }
  };

  Impl(std::filesystem::path path, std::uint64_t uid, std::string binding,
       Dispatch callback, LocalHandsLimits policy)
      : endpoint(std::move(path)), head_uid(uid),
        binding_id(checked_binding(std::move(binding))),
        dispatch(std::move(callback)), limits(checked_limits(policy)),
        workers(limits.workers), blocking_workers(limits.blocking_workers) {
    if (!dispatch || head_uid > std::numeric_limits<uid_t>::max())
      throw std::invalid_argument("Invalid local execution server policy");
    frame_bound(limits.frame_bytes, std::numeric_limits<std::uint32_t>::max());
    endpoint_path(endpoint, ::geteuid());
    if (std::filesystem::exists(std::filesystem::symlink_status(endpoint)))
      throw std::runtime_error("The execution endpoint already exists; inspect "
                               "its owner before recovery");
    acceptor.open();
    acceptor.bind(asio::local::stream_protocol::endpoint(endpoint.string()));
    struct stat metadata{};
    if (::chmod(endpoint.c_str(), 0600) != 0 ||
        ::lstat(endpoint.c_str(), &metadata) != 0) {
      ::unlink(endpoint.c_str());
      throw std::runtime_error("Cannot protect the execution endpoint");
    }
    device = metadata.st_dev;
    inode = metadata.st_ino;
    try {
      acceptor.listen(
          static_cast<int>(std::min<std::size_t>(limits.connections, 128)));
      Accept();
      thread = std::thread([this] { io.run(); });
    } catch (...) {
      ::unlink(endpoint.c_str());
      throw;
    }
  }
  void Accept() {
    auto connection = std::make_shared<Connection>(*this);
    acceptor.async_accept(connection->socket, [this, connection](Error error) {
      if (stopping)
        return;
      if (!error) {
        try {
          if (connections.size() < limits.connections &&
              peer_uid(connection->socket) == head_uid) {
            connections.emplace(connection.get(), connection);
            connection->Read();
          } else
            connection->Close();
        } catch (const std::exception &) {
          connection->Close();
        }
      }
      Accept();
    });
  }
  ~Impl() {
    // Stop accepting before joining workers. Keep I/O alive while the last
    // admitted call completes, so callbacks cannot refer to a destroyed owner.
    std::promise<void> stopped;
    auto ready = stopped.get_future();
    asio::post(io, [this, &stopped] {
      stopping = true;
      Error ignored;
      acceptor.close(ignored);
      while (!connections.empty())
        connections.begin()->second->Close();
      stopped.set_value();
    });
    ready.wait();
    workers.join();
    blocking_workers.join();
    keep_alive.reset();
    if (thread.joinable())
      thread.join();
    struct stat metadata{};
    if (::lstat(endpoint.c_str(), &metadata) == 0 &&
        S_ISSOCK(metadata.st_mode) && metadata.st_dev == device &&
        metadata.st_ino == inode)
      ::unlink(endpoint.c_str());
  }
};

LocalHandsServer::LocalHandsServer(std::filesystem::path endpoint,
                                   std::uint64_t head_uid,
                                   std::string binding_id, Dispatch dispatch,
                                   LocalHandsLimits limits)
    : impl_(std::make_unique<Impl>(std::move(endpoint), head_uid,
                                   std::move(binding_id), std::move(dispatch),
                                   limits)) {}
LocalHandsServer::~LocalHandsServer() = default;

LocalHandsClient::LocalHandsClient(std::filesystem::path endpoint,
                                   std::uint64_t hands_uid,
                                   std::string binding_id,
                                   std::size_t frame_bytes)
    : endpoint_(std::move(endpoint)), hands_uid_(hands_uid),
      binding_id_(checked_binding(std::move(binding_id))),
      frame_bytes_(frame_bytes) {
  if (hands_uid > std::numeric_limits<uid_t>::max())
    throw std::invalid_argument("Invalid execution owner UID");
  frame_bound(frame_bytes, 64 * 1024 * 1024);
  endpoint_path(endpoint_, hands_uid_);
}
Json LocalHandsClient::Call(const std::string &operation, const Json &request,
                            std::chrono::milliseconds timeout,
                            std::stop_token stop) const {
  if (stop.stop_requested())
    throw std::runtime_error("The local execution observation was cancelled");
  if (timeout.count() <= 0)
    throw std::invalid_argument(
        "A local execution call requires a positive deadline");
  if (operation.empty() || operation.size() > 128 ||
      operation.find('\0') != std::string::npos || !request.is_object())
    throw std::invalid_argument("Invalid local execution request");
  const auto id = request_id();
  std::string payload = Json{
      {"requestId", id},
      {"bindingId", binding_id_},
      {"operation", operation},
      {"argument", request}}.dump();
  frame_bound(payload.size(), frame_bytes_);
  const auto deadline = Clock::now() + timeout;
  asio::io_context io;
  Socket socket(io);
  asio::steady_timer timer(io);
  // Socket mutation stays on its I/O thread. A closed observation neither
  // cancels the retained owner action nor retries it.
  std::stop_callback cancellation(stop, [&] {
    asio::post(io, [&] {
      Error ignored;
      socket.close(ignored);
    });
  });
  const auto run = [&](auto start) {
    if (stop.stop_requested())
      throw std::runtime_error("The local execution observation was cancelled");
    if (Clock::now() >= deadline)
      throw std::runtime_error(
          "The local execution deadline expired; effect is not retried");
    Error outcome;
    timer.expires_at(deadline);
    timer.async_wait([&](Error error) {
      if (!error) {
        Error ignored;
        socket.close(ignored);
      }
    });
    start([&](Error error, std::size_t) {
      outcome = error;
      timer.cancel();
    });
    io.run();
    io.restart();
    if (stop.stop_requested())
      throw std::runtime_error("The local execution observation was cancelled");
    if (outcome)
      throw boost::system::system_error(
          outcome, "Local execution transport; effect is not retried");
  };
  run([&](auto done) {
    socket.async_connect(
        asio::local::stream_protocol::endpoint(endpoint_.string()),
        [done](Error error) { done(error, 0); });
  });
  if (peer_uid(socket) != hands_uid_)
    throw std::runtime_error("The local execution server has another identity");
  auto head = header(payload.size());
  const std::array<asio::const_buffer, 2> buffers{asio::buffer(head),
                                                  asio::buffer(payload)};
  run([&](auto done) { asio::async_write(socket, buffers, done); });
  run([&](auto done) { asio::async_read(socket, asio::buffer(head), done); });
  frame_bound(size_of(head), frame_bytes_);
  payload.resize(size_of(head));
  run([&](auto done) {
    asio::async_read(socket, asio::buffer(payload), done);
  });
  auto response = parse_frame(payload);
  if (!response.is_object() || response.size() != 3 ||
      response.at("bindingId") != binding_id_ ||
      response.at("requestId") != id ||
      (response.contains("result") == response.contains("error")))
    throw std::runtime_error(
        "The local execution response has another request identity");
  if (response.contains("error"))
    throw std::runtime_error(
        response.at("error").at("message").get<std::string>());
  return std::move(response.at("result"));
}
} // namespace naim::execution
