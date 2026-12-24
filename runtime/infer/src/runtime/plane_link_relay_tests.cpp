#include "naim/runtime/infer/runtime/plane_link_relay.h"

#include "plane_link_handshake.h"

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using naim::infer::PlaneLinkRelay;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("plane link relay: " + message);
  }
}

class SocketPair final {
 public:
  SocketPair() {
    Expect(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets_.data()) == 0,
           "could not create a local handshake socket pair");
  }
  ~SocketPair() {
    close(sockets_[0]);
    close(sockets_[1]);
  }
  SocketPair(const SocketPair&) = delete;
  SocketPair& operator=(const SocketPair&) = delete;

  int Local() const { return sockets_[0]; }
  int Peer() const { return sockets_[1]; }

 private:
  std::array<int, 2> sockets_{-1, -1};
};

void TestHandshakeDeadline() {
  using namespace std::chrono_literals;
  using Clock = std::chrono::steady_clock;
  using naim::infer::plane_link::ReadLine;
  using naim::infer::plane_link::SendLine;

  const SocketPair sockets;
  const std::string input = "hello\nx";
  Expect(send(sockets.Peer(), input.data(), input.size(), MSG_NOSIGNAL) ==
             static_cast<ssize_t>(input.size()),
         "could not queue a line and a stream byte");

  const auto expired = Clock::now() - 1ms;
  std::string line;
  Expect(!ReadLine(sockets.Local(), &line, expired),
         "an expired read must refuse a queued handshake line");
  Expect(!SendLine(sockets.Local(), "late\n", expired),
         "an expired send must refuse a writable socket");
  char byte = 0;
  Expect(recv(sockets.Peer(), &byte, 1, MSG_DONTWAIT) < 0 &&
             (errno == EAGAIN || errno == EWOULDBLOCK),
         "an expired send must leave the peer socket empty");

  Expect(ReadLine(sockets.Local(), &line, Clock::now() + 1s) && line == "hello",
         "a current deadline must allow the queued line without its newline");
  Expect(recv(sockets.Local(), &byte, 1, MSG_DONTWAIT) == 1 && byte == 'x',
         "reading a handshake line must leave the next stream byte available");
  Expect(SendLine(sockets.Local(), "reply\n", Clock::now() + 1s) &&
             ReadLine(sockets.Peer(), &line, Clock::now() + 1s) && line == "reply",
         "the peer must receive a handshake line sent before the deadline");

  const SocketPair empty;
  auto timed_read = std::async(std::launch::async, [&empty] {
    std::string ignored;
    const auto deadline = Clock::now() + 20ms;
    return !ReadLine(empty.Local(), &ignored, deadline) && Clock::now() >= deadline;
  });
  if (timed_read.wait_for(2s) != std::future_status::ready) {
    shutdown(empty.Peer(), SHUT_RDWR);
    Expect(false, "an empty handshake read waited beyond its short deadline");
  }
  Expect(timed_read.get(), "an empty handshake read must expire at the deadline");
}

int FreePort() {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t size = sizeof(address);
  bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
  getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size);
  close(fd);
  return ntohs(address.sin_port);
}

// A server that sends back each received block once.
int StartEchoServer() {
  const int listener = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t size = sizeof(address);
  bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address));
  listen(listener, 8);
  getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size);
  std::thread([listener] {
    while (true) {
      const int client = accept(listener, nullptr, nullptr);
      if (client < 0) return;
      std::thread([client] {
        char buffer[256];
        ssize_t count = 0;
        while ((count = recv(client, buffer, sizeof(buffer), 0)) > 0) {
          send(client, buffer, static_cast<std::size_t>(count), MSG_NOSIGNAL);
        }
        close(client);
      }).detach();
    }
  }).detach();
  return ntohs(address.sin_port);
}

void StartRelay(PlaneLinkRelay::Options options) {
  const std::string ready = options.ready_file;
  std::filesystem::remove(ready);
  std::thread([options = std::move(options)]() mutable {
    PlaneLinkRelay(std::move(options)).Run();
  }).detach();
  for (int attempt = 0; attempt < 200 && !std::filesystem::exists(ready); ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  Expect(std::filesystem::exists(ready), "the relay did not start");
}

// Sends the text through a new connection to the port and returns the answer.
std::string Exchange(int port, const std::string& text) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(static_cast<std::uint16_t>(port));
  timeval timeout{};
  timeout.tv_sec = 5;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    close(fd);
    return "<no connect>";
  }
  send(fd, text.data(), text.size(), MSG_NOSIGNAL);
  shutdown(fd, SHUT_WR);
  std::string answer;
  char buffer[256];
  ssize_t count = 0;
  while ((count = recv(fd, buffer, sizeof(buffer), 0)) > 0) {
    answer.append(buffer, static_cast<std::size_t>(count));
  }
  close(fd);
  return answer;
}

class RelayClient final {
 public:
  explicit RelayClient(int port) : fd_(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
    Expect(fd_ >= 0, "could not open a client socket");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    const timeval timeout{2, 0};
    if (setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        connect(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
      close(fd_);
      throw std::runtime_error("could not connect to the test relay");
    }
  }
  ~RelayClient() { close(fd_); }
  RelayClient(const RelayClient&) = delete;
  RelayClient& operator=(const RelayClient&) = delete;
  int Fd() const { return fd_; }

 private:
  int fd_;
};

std::string TempPath(const std::string& name) {
  const char* root = std::getenv("TMPDIR");
  return (std::filesystem::path(root != nullptr ? root : "/tmp") / name).string();
}

void TestPendingHandshakeSlots() {
  using namespace std::chrono_literals;
  using Clock = std::chrono::steady_clock;
  using naim::infer::plane_link::ReadLine;
  using naim::infer::plane_link::SendLine;

  const int echo = StartEchoServer();
  const int port = FreePort();
  StartRelay({PlaneLinkRelay::Mode::In, port, "127.0.0.1", echo, "slots-test-key", 2,
              TempPath("naim-plane-link-pending-ready"), 1});

  const RelayClient active(port);
  std::string hello;
  constexpr std::string_view prefix = "NAIM-PLANE-LINK-1 ";
  Expect(ReadLine(active.Fd(), &hello, Clock::now() + 2s) && hello.starts_with(prefix),
         "the first client did not receive a handshake");
  const auto proof = PlaneLinkRelay::Proof("slots-test-key", hello.substr(prefix.size()));
  Expect(SendLine(active.Fd(), proof + "\nworking\n", Clock::now() + 2s),
         "the first client could not send a proof and stream data");
  std::string answer;
  Expect(ReadLine(active.Fd(), &answer, Clock::now() + 2s) && answer == "working",
         "the first client did not become an active relay");

  {
    const RelayClient pending(port);
    Expect(ReadLine(pending.Fd(), &hello, Clock::now() + 2s) && hello.starts_with(prefix),
           "an active relay still holds a pending handshake slot");

    const RelayClient extra(port);
    char byte = 0;
    Expect(recv(extra.Fd(), &byte, 1, 0) == 0,
           "the relay admitted a connection above the handshake limit");
    Expect(SendLine(active.Fd(), "continuous\n", Clock::now() + 2s) &&
               ReadLine(active.Fd(), &answer, Clock::now() + 2s) && answer == "continuous",
           "the established stream stopped while a pending handshake occupied its slot");
  }

  bool recovered = false;
  const auto deadline = Clock::now() + 2s;
  while (!recovered && Clock::now() < deadline) {
    const RelayClient next(port);
    recovered = ReadLine(next.Fd(), &hello, deadline) && hello.starts_with(prefix);
    if (!recovered) std::this_thread::sleep_for(10ms);
  }
  Expect(recovered, "a closed pending connection did not release its handshake slot");
}

}  // namespace

int plane_link_relay_tests() {
  TestHandshakeDeadline();
  TestPendingHandshakeSlots();
  std::cout << "ok: plane link handshake deadline" << '\n';

  const std::string proof = PlaneLinkRelay::Proof("key-a", "challenge");
  Expect(proof.size() == 64, "proof is a SHA-256 hex value");
  Expect(PlaneLinkRelay::ProofMatches("key-a", "challenge", proof), "proof matches");
  Expect(!PlaneLinkRelay::ProofMatches("key-b", "challenge", proof), "other key");
  Expect(!PlaneLinkRelay::ProofMatches("key-a", "other", proof), "other challenge");
  Expect(!PlaneLinkRelay::ProofMatches("key-a", "challenge", proof.substr(1)), "short proof");
  std::cout << "ok: plane link proof\n";

  std::string host;
  int port = 0;
  PlaneLinkRelay::ParseTarget("10.102.0.2:28694", &host, &port);
  Expect(host == "10.102.0.2" && port == 28694, "ipv4 target");
  PlaneLinkRelay::ParseTarget("[fd00::2]:80", &host, &port);
  Expect(host == "fd00::2" && port == 80, "ipv6 target");
  for (const char* wrong : {"10.102.0.2", ":80", "host:", "host:0", "host:70000", "host:8x"}) {
    bool thrown = false;
    try {
      PlaneLinkRelay::ParseTarget(wrong, &host, &port);
    } catch (const std::exception&) {
      thrown = true;
    }
    Expect(thrown, std::string("wrong target ") + wrong);
  }
  std::cout << "ok: plane link target\n";

  {
    const char* in_args[] = {"naim-plane-link", "in", "--listen-port", "28686",
                             "--target", "infer-plane-b:28686"};
    const auto options = PlaneLinkRelay::ParseArguments(6, in_args);
    Expect(options.mode == PlaneLinkRelay::Mode::In && options.listen_port == 28686 &&
               options.target_host == "infer-plane-b" && options.target_port == 28686 &&
               options.key.empty(),
           "link-in arguments");
    const char* out_args[] = {"naim-plane-link", "out", "--target", "10.102.0.2:28686",
                              "--listen-port", "28686"};
    Expect(PlaneLinkRelay::ParseArguments(6, out_args).mode == PlaneLinkRelay::Mode::Out,
           "link-out arguments in any order");
    const std::vector<std::vector<const char*>> wrong_args = {
        {"naim-plane-link"},
        {"naim-plane-link", "both", "--listen-port", "1", "--target", "a:1"},
        {"naim-plane-link", "in", "--target", "a:1"},
        {"naim-plane-link", "in", "--listen-port", "1"},
        {"naim-plane-link", "in", "--listen-port", "0", "--target", "a:1"},
        {"naim-plane-link", "in", "--listen-port", "1x", "--target", "a:1"},
        {"naim-plane-link", "in", "--listen-port", "1", "--target"},
        {"naim-plane-link", "in", "--listen-port", "1", "--target", "a:1", "--key", "k"}};
    for (const auto& args : wrong_args) {
      bool thrown = false;
      try {
        PlaneLinkRelay::ParseArguments(static_cast<int>(args.size()), args.data());
      } catch (const std::exception&) {
        thrown = true;
      }
      Expect(thrown, "wrong arguments are refused (" + std::to_string(args.size()) + ")");
    }
  }
  std::cout << "ok: plane link arguments\n";

  const int echo = StartEchoServer();
  const int in_port = FreePort();
  StartRelay({PlaneLinkRelay::Mode::In, in_port, "127.0.0.1", echo, "plane-key", 4,
              TempPath("naim-plane-link-in-ready")});
  const int out_port = FreePort();
  StartRelay({PlaneLinkRelay::Mode::Out, out_port, "127.0.0.1", in_port, "plane-key", 4,
              TempPath("naim-plane-link-out-ready")});
  Expect(Exchange(out_port, "GET /health") == "GET /health", "relay with the plane key");
  const std::string large(300000, 'x');
  Expect(Exchange(out_port, large) == large, "relay of a large stream");
  std::cout << "ok: plane link relay\n";

  const int wrong_port = FreePort();
  StartRelay({PlaneLinkRelay::Mode::Out, wrong_port, "127.0.0.1", in_port, "other-key", 4,
              TempPath("naim-plane-link-wrong-ready")});
  Expect(Exchange(wrong_port, "GET /health").empty(), "link-in refuses a wrong key");
  // A direct connection to link-in without the handshake gets only the challenge.
  const std::string direct = Exchange(in_port, "GET /health\n");
  Expect(direct.starts_with("NAIM-PLANE-LINK-1 ") && direct.find("GET") == std::string::npos,
         "link-in refuses a connection without the handshake");
  std::cout << "ok: plane link refuses wrong keys\n";
  return 0;
}
