#include "naim/execution/local_hands.h"
#include "naim/execution/process_protocol.h"
#include "naim/execution/task_files.h"

#include <atomic>
#include <boost/asio.hpp>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unistd.h>

using namespace naim::execution;
using namespace std::chrono_literals;
namespace asio = boost::asio;
namespace {
int checks = 0;
void expect(bool condition, const char *message) {
  ++checks;
  if (!condition)
    throw std::runtime_error(message);
}
template <class F> void rejects(F call, const char *message) {
  bool rejected = false;
  try {
    call();
  } catch (const std::exception &) {
    rejected = true;
  }
  expect(rejected, message);
}
struct Scratch {
  std::filesystem::path root;
  Scratch() {
    char pattern[] = "/tmp/naim-hands-XXXXXX";
    const auto path = ::mkdtemp(pattern);
    if (!path)
      throw std::runtime_error("Cannot create IPC fixture folder");
    root = std::filesystem::canonical(path);
  }
  ~Scratch() {
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
  }
};
void rejected_frame(const std::filesystem::path &endpoint,
                    const std::string &payload,
                    std::uint32_t declared_size = 0) {
  asio::io_context io;
  asio::local::stream_protocol::socket socket(io);
  socket.connect(asio::local::stream_protocol::endpoint(endpoint.string()));
  const auto size = declared_size ? declared_size
                                  : static_cast<std::uint32_t>(payload.size());
  const std::array<unsigned char, 4> head{
      static_cast<unsigned char>(size >> 24),
      static_cast<unsigned char>(size >> 16),
      static_cast<unsigned char>(size >> 8), static_cast<unsigned char>(size)};
  asio::write(socket, asio::buffer(head));
  if (!payload.empty())
    asio::write(socket, asio::buffer(payload));
  std::array<char, 4> reply;
  boost::system::error_code error;
  expect(socket.read_some(asio::buffer(reply), error) == 0 && bool(error),
         "A malformed frame reached dispatch");
}
} // namespace
int main(int argc, char **argv) {
  if (argc == 3 && std::string(argv[1]) == "--fixture") {
    std::ofstream(argv[2], std::ios::app) << "effect\n";
    return 17;
  }
  try {
    Scratch scratch;
    const auto endpoint = scratch.root / "rpc";
    const auto uid = static_cast<std::uint64_t>(::geteuid());
    std::atomic<int> calls{0};
    std::mutex mutex;
    std::condition_variable changed;
    bool waiting = false, release = false;
    LocalHandsLimits limits;
    limits.workers = 1;
    limits.blocking_workers = 1;
    limits.frame_timeout = 250ms;
    auto server = std::make_unique<LocalHandsServer>(
        endpoint, uid, "fixture-binding",
        [&](const std::string &operation, const Json &request) -> Json {
          ++calls;
          if (operation == "process_wait") {
            std::unique_lock lock(mutex);
            waiting = true;
            changed.notify_all();
            changed.wait_for(lock, 3s, [&] { return release; });
            return {{"released", release}};
          }
          if (operation == "process_stop") {
            std::lock_guard lock(mutex);
            release = true;
            changed.notify_all();
          }
          if (operation == "failed")
            throw std::runtime_error("Owner failure remains a failure");
          return request;
        },
        limits);
    LocalHandsClient client(endpoint, uid, "fixture-binding");
    {
      const auto count = calls.load();
      LocalHandsClient wrong_scope(endpoint, uid, "another-task-binding");
      rejects([&] { wrong_scope.Call("echo", Json::object(), 1s); },
              "Another task binding reached the execution owner");
      expect(calls == count, "Task binding verification ran after dispatch");
    }
    const Json data{{"text", (std::string("nul\0", 4) + "UTF-8: Привет 😀")},
                    {"value", 42}};
    expect(client.Call("echo", data, 2s) == data,
           "Local IPC changed payload bytes");
    rejects([&] { client.Call("failed", Json::object(), 2s); },
            "A failed operation became success");
    rejects(
        [&] { LocalHandsClient wrong(endpoint, uid + 1, "fixture-binding"); },
        "Another server UID was accepted");
    rejects(
        [&] {
          LocalHandsServer duplicate(
              endpoint, uid, "fixture-binding",
              [](auto &, auto &) { return Json::object(); });
        },
        "A live endpoint was replaced");
    const auto before = calls.load();
    rejected_frame(endpoint, "", 1024 * 1024 + 1);
    rejected_frame(endpoint, "{broken JSON");
    rejected_frame(endpoint, Json{{"requestId", "spoof"},
                                  {"bindingId", "fixture-binding"},
                                  {"operation", "echo"},
                                  {"argument", Json::object()},
                                  {"principal", "other-owner"}}
                                 .dump());
    std::string nested = "{\"requestId\":\"deep\",\"bindingId\":\"fixture-"
                         "binding\",\"operation\":\"echo\","
                         "\"argument\":{\"data\":";
    nested += std::string(200, '[');
    nested += "0";
    nested += std::string(200, ']');
    nested += "}}";
    rejected_frame(endpoint, nested);
    expect(calls == before, "Invalid envelopes called the owner");
    auto wait = std::async(std::launch::async, [&] {
      return client.Call("process_wait", Json::object(), 2s);
    });
    {
      std::unique_lock lock(mutex);
      expect(changed.wait_for(lock, 1s, [&] { return waiting; }),
             "Blocking operation did not start");
    }
    const auto start = std::chrono::steady_clock::now();
    expect(client.Call("process_state", {{"ready", true}}, 500ms).at("ready") ==
               true,
           "A wait blocked the state lane");
    client.Call("process_stop", Json::object(), 500ms);
    expect(std::chrono::steady_clock::now() - start < 500ms,
           "Stop waited behind an observation");
    expect(wait.get().at("released") == true,
           "Stop did not wake a waiting operation");
    server.reset();
    expect(!std::filesystem::exists(endpoint),
           "Graceful server shutdown left its socket");
    {
      LocalHandsServer denied(endpoint, uid + 1, "fixture-binding",
                              [&](auto &, auto &) {
                                ++calls;
                                return Json::object();
                              });
      const auto count = calls.load();
      rejects([&] { client.Call("echo", Json::object(), 1s); },
              "Another Head UID reached dispatch");
      expect(calls == count, "Peer authentication ran after dispatch");
    }
    {
      auto bounded = limits;
      bounded.connections = 1;
      bounded.frame_timeout = 100ms;
      LocalHandsServer quota(
          endpoint, uid, "fixture-binding",
          [&](auto &, const Json &value) {
            ++calls;
            return value;
          },
          bounded);
      asio::io_context io;
      asio::local::stream_protocol::socket idle(io);
      idle.connect(asio::local::stream_protocol::endpoint(endpoint.string()));
      const std::string message = Json{
          {"requestId", "quota"},
          {"bindingId", "fixture-binding"},
          {"operation", "echo"},
          {"argument",
           Json::object()}}.dump();
      const auto length = static_cast<std::uint32_t>(message.size());
      const std::array<unsigned char, 4> head{
          static_cast<unsigned char>(length >> 24),
          static_cast<unsigned char>(length >> 16),
          static_cast<unsigned char>(length >> 8),
          static_cast<unsigned char>(length)};
      asio::write(idle, asio::buffer(head));
      asio::write(idle, asio::buffer(message));
      std::array<unsigned char, 4> reply{};
      asio::read(idle, asio::buffer(reply));
      const auto size = (std::size_t(reply[0]) << 24) |
                        (std::size_t(reply[1]) << 16) |
                        (std::size_t(reply[2]) << 8) | reply[3];
      std::string response(size, '\0');
      asio::read(idle, asio::buffer(response));
      const auto count = calls.load();
      rejects([&] { client.Call("echo", Json::object(), 1s); },
              "The connection budget was ignored");
      expect(calls == count, "An excess connection called the owner");
      boost::system::error_code closed;
      expect(idle.read_some(asio::buffer(reply), closed) == 0 && bool(closed),
             "An idle frame kept its slot forever");
      expect(client.Call("echo", {{"reused", true}}, 1s).at("reused") == true,
             "A closed connection did not release its slot");
    }
    {
      waiting = false;
      release = false;
      auto closing = std::make_unique<LocalHandsServer>(
          endpoint, uid, "fixture-binding",
          [&](const auto &, const Json &) {
            std::unique_lock lock(mutex);
            waiting = true;
            changed.notify_all();
            changed.wait_for(lock, 2s, [&] { return release; });
            return Json{{"done", true}};
          },
          limits);
      auto caller = std::async(std::launch::async, [&] {
        try {
          client.Call("process_wait", Json::object(), 2s);
        } catch (const std::exception &) {
        }
      });
      {
        std::unique_lock lock(mutex);
        expect(changed.wait_for(lock, 1s, [&] { return waiting; }),
               "Shutdown fixture did not start");
      }
      auto shutdown = std::async(std::launch::async, [&] { closing.reset(); });
      expect(shutdown.wait_for(20ms) == std::future_status::timeout,
             "Shutdown discarded an admitted callback");
      {
        std::lock_guard lock(mutex);
        release = true;
        changed.notify_all();
      }
      expect(shutdown.wait_for(2s) == std::future_status::ready,
             "Shutdown did not join the callback");
      shutdown.get();
      caller.get();
    }
    ProcessSessions owner(scratch.root / "processes", "verified-principal",
                          [](const ProcessStartRequest &request) {
                            // Native scratch admission only. Linux confinement
                            // has separate checks.
                            ProcessLaunch launch;
                            launch.executable = request.executable;
                            launch.arguments = request.arguments;
                            launch.working_directory =
                                std::filesystem::absolute(
                                    request.working_directory);
                            return launch;
                          });
    ProcessProtocol protocol(owner);
    std::atomic<int> start_calls{0};
    {
      LocalHandsServer retained(
          endpoint, uid, "fixture-binding",
          [&](const auto &operation, const auto &request) {
            auto result =
                protocol.Call("verified-principal", operation, request);
            if (operation == "process_start" && ++start_calls == 1)
              std::this_thread::sleep_for(200ms);
            return result;
          });
      Json request{
          {"operationId", "ipc-effect-once-0001"},
          {"taskId", "authorized-task"},
          {"executable", std::filesystem::canonical(argv[0]).string()},
          {"arguments",
           Json::array({"--fixture", (scratch.root / "effect").string()})},
          {"directory", scratch.root.string()},
          {"terminal", false},
          {"rows", 24},
          {"columns", 80}};
      rejects([&] { client.Call("process_start", request, 30ms); },
              "Lost reply fixture did not time out");
      const auto result = client.Call("process_start", request, 2s);
      const auto session =
          result.at("session").at("sessionId").get<std::string>();
      const auto finished = client.Call(
          "process_wait", {{"sessionId", session}, {"timeoutMs", 2000}}, 3s);
      expect(finished.at("session").at("exitCode") == 17,
             "IPC reported a proxy exit instead of the process");
      expect(TaskFile(scratch.root, "effect", {}).read_bytes(100) == "effect\n",
             "A lost acknowledgement replayed the process effect");
      expect(start_calls == 2, "The transport retried an effect on its own");
    }
    {
      std::mutex cancel_mutex;
      std::condition_variable cancel_changed;
      bool entered = false, release_wait = false;
      std::atomic<int> submissions{0};
      LocalHandsLimits cancel_limits;
      cancel_limits.frame_timeout = 5s;
      LocalHandsServer cancellable(
          scratch.root / "cancel-rpc", uid, "cancel-binding",
          [&](const std::string &operation, const Json &) -> Json {
            std::unique_lock lock(cancel_mutex);
            if (operation == "process_wait") {
              ++submissions;
              entered = true;
              cancel_changed.notify_all();
              cancel_changed.wait_for(lock, 3s, [&] { return release_wait; });
            } else {
              release_wait = true;
              cancel_changed.notify_all();
            }
            return {{"submissions", submissions.load()}};
          },
          cancel_limits);
      LocalHandsClient observer(scratch.root / "cancel-rpc", uid,
                                "cancel-binding");
      std::stop_source before_submission;
      before_submission.request_stop();
      rejects(
          [&] {
            observer.Call("process_wait", Json::object(), 5s,
                          before_submission.get_token());
          },
          "A cancelled observation submitted a request");
      expect(submissions == 0, "Pre-cancellation reached the owner");
      std::stop_source stop_observation;
      auto observing = std::async(std::launch::async, [&] {
        try {
          observer.Call("process_wait", Json::object(), 5s,
                        stop_observation.get_token());
        } catch (const std::exception &error) {
          return std::string(error.what());
        }
        return std::string{};
      });
      {
        std::unique_lock lock(cancel_mutex);
        expect(cancel_changed.wait_for(lock, 1s, [&] { return entered; }),
               "The cancellation fixture did not enter its owner");
      }
      stop_observation.request_stop();
      expect(observing.wait_for(500ms) == std::future_status::ready,
             "Cancellation waited for the five-second transport deadline");
      expect(observing.get().find("cancelled") != std::string::npos,
             "The observation did not report cancellation");
      expect(
          observer.Call("process_stop", Json::object(), 1s).at("submissions") ==
              1,
          "Cancellation repeated the owner action");
    }
    std::cout << "Local execution IPC: " << checks << " checks PASS\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
