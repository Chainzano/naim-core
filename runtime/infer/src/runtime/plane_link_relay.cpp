#include "naim/runtime/infer/runtime/plane_link_relay.h"

#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include "naim/security/crypto_utils.h"
#include "plane_link_handshake.h"

namespace naim::infer {

namespace {

constexpr const char* kHello = "NAIM-PLANE-LINK-1 ";
constexpr std::size_t kMaxLine = 256;
constexpr auto kHandshakeTimeout = std::chrono::seconds(10);
constexpr int kConnectSeconds = 5;

void Log(const std::string& message) {
  std::cerr << "[naim-plane-link] " << message << "\n" << std::flush;
}

void SetTimeout(int fd, int option, int seconds) {
  timeval value{};
  value.tv_sec = seconds;
  setsockopt(fd, SOL_SOCKET, option, &value, sizeof(value));
}

bool SendAll(int fd, const std::string& data) {
  std::size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t count = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) return false;
    sent += static_cast<std::size_t>(count);
  }
  return true;
}

bool WaitUntil(int fd, short events, plane_link::Deadline deadline) {
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return false;
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
    pollfd item{fd, events, 0};
    const int ready = poll(&item, 1, static_cast<int>(remaining.count()));
    if (ready < 0 && errno == EINTR) continue;
    return ready > 0 && (item.revents & events) != 0 &&
           std::chrono::steady_clock::now() < deadline;
  }
}

int Connect(const std::string& host, int port) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* result = nullptr;
  if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &result) != 0) {
    return -1;
  }
  int fd = -1;
  for (addrinfo* item = result; item != nullptr; item = item->ai_next) {
    fd = socket(item->ai_family, item->ai_socktype | SOCK_CLOEXEC, item->ai_protocol);
    if (fd < 0) continue;
    // On Linux, SO_SNDTIMEO also limits connect().
    SetTimeout(fd, SO_SNDTIMEO, kConnectSeconds);
    if (connect(fd, item->ai_addr, item->ai_addrlen) == 0) {
      SetTimeout(fd, SO_SNDTIMEO, 0);
      break;
    }
    close(fd);
    fd = -1;
  }
  freeaddrinfo(result);
  return fd;
}

struct ReleaseConnectionSlot {
  void operator()(std::atomic<std::size_t>* counter) const { counter->fetch_sub(1); }
};

using ConnectionSlot = std::unique_ptr<std::atomic<std::size_t>, ReleaseConnectionSlot>;

ConnectionSlot TryConnectionSlot(std::atomic<std::size_t>& counter, std::size_t limit) {
  auto occupied = counter.load();
  while (occupied < limit) {
    if (counter.compare_exchange_weak(occupied, occupied + 1)) {
      return ConnectionSlot(&counter);
    }
  }
  return {};
}

class Socket final {
 public:
  explicit Socket(int fd) : fd_(fd) {}
  ~Socket() { if (fd_ >= 0) close(fd_); }
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  int Get() const { return fd_; }

 private:
  int fd_;
};

}  // namespace

namespace plane_link {

bool SendLine(int fd, const std::string& data, Deadline deadline) {
  std::size_t sent = 0;
  while (sent < data.size()) {
    if (!WaitUntil(fd, POLLOUT, deadline)) return false;
    const ssize_t count = send(fd, data.data() + sent, data.size() - sent,
                               MSG_NOSIGNAL | MSG_DONTWAIT);
    if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
    if (count <= 0) return false;
    sent += static_cast<std::size_t>(count);
  }
  return std::chrono::steady_clock::now() < deadline;
}

// Read only the handshake line. The next byte can belong to the stream.
bool ReadLine(int fd, std::string* line, Deadline deadline) {
  line->clear();
  while (line->size() < kMaxLine) {
    if (!WaitUntil(fd, POLLIN, deadline)) return false;
    char value = 0;
    const ssize_t count = recv(fd, &value, 1, MSG_DONTWAIT);
    if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
    if (count <= 0) return false;
    if (value == '\n') return std::chrono::steady_clock::now() < deadline;
    line->push_back(value);
  }
  return false;
}

}  // namespace plane_link

PlaneLinkRelay::PlaneLinkRelay(Options options) : options_(std::move(options)) {}

std::string PlaneLinkRelay::Proof(const std::string& key, const std::string& challenge) {
  return ComputeHmacSha256Hex(key, "naim-plane-link-v1|" + challenge);
}

bool PlaneLinkRelay::ProofMatches(const std::string& key, const std::string& challenge,
                                  const std::string& proof) {
  const std::string expected = Proof(key, challenge);
  if (proof.size() != expected.size()) return false;
  unsigned char difference = 0;
  for (std::size_t index = 0; index < expected.size(); ++index) {
    difference |= static_cast<unsigned char>(expected[index] ^ proof[index]);
  }
  return difference == 0;
}

void PlaneLinkRelay::ParseTarget(const std::string& value, std::string* host, int* port) {
  const std::size_t colon = value.rfind(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= value.size()) {
    throw std::invalid_argument("the plane link target must be <host>:<port>: " + value);
  }
  std::string name = value.substr(0, colon);
  if (name.size() > 2 && name.front() == '[' && name.back() == ']') {
    name = name.substr(1, name.size() - 2);
  }
  std::size_t used = 0;
  const int number = std::stoi(value.substr(colon + 1), &used);
  if (used != value.size() - colon - 1 || number <= 0 || number > 65535) {
    throw std::invalid_argument("the plane link target has a wrong port: " + value);
  }
  *host = std::move(name);
  *port = number;
}

PlaneLinkRelay::Options PlaneLinkRelay::ParseArguments(int argc, const char* const* argv) {
  Options options;
  if (argc < 2 || (std::string(argv[1]) != "in" && std::string(argv[1]) != "out")) {
    throw std::invalid_argument("the first argument must be in or out");
  }
  options.mode = std::string(argv[1]) == "in" ? Mode::In : Mode::Out;
  std::string target;
  for (int index = 2; index < argc; ++index) {
    const std::string option = argv[index];
    if (index + 1 >= argc) {
      throw std::invalid_argument(option + " requires a value");
    }
    const std::string value = argv[++index];
    if (option == "--listen-port") {
      std::size_t used = 0;
      options.listen_port = std::stoi(value, &used);
      if (used != value.size() || options.listen_port <= 0 || options.listen_port > 65535) {
        throw std::invalid_argument("wrong --listen-port: " + value);
      }
    } else if (option == "--target") {
      target = value;
    } else {
      throw std::invalid_argument("unknown argument: " + option);
    }
  }
  if (options.listen_port == 0 || target.empty()) {
    throw std::invalid_argument("--listen-port and --target are required");
  }
  ParseTarget(target, &options.target_host, &options.target_port);
  return options;
}

void PlaneLinkRelay::Pipe(int first, int second) {
  std::array<pollfd, 2> fds{{{first, POLLIN, 0}, {second, POLLIN, 0}}};
  std::array<bool, 2> open{true, true};
  std::array<char, 64 * 1024> buffer{};
  while (open[0] || open[1]) {
    for (std::size_t index = 0; index < fds.size(); ++index) {
      fds[index].events = open[index] ? POLLIN : 0;
      fds[index].revents = 0;
    }
    if (poll(fds.data(), fds.size(), -1) < 0) {
      if (errno == EINTR) continue;
      return;
    }
    for (std::size_t index = 0; index < fds.size(); ++index) {
      if (!open[index] || (fds[index].revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;
      const int from = fds[index].fd;
      const int to = fds[1 - index].fd;
      const ssize_t count = recv(from, buffer.data(), buffer.size(), 0);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) {
        open[index] = false;
        shutdown(to, SHUT_WR);
        if (count < 0) return;
        continue;
      }
      if (!SendAll(to, std::string(buffer.data(), static_cast<std::size_t>(count)))) return;
    }
  }
}

bool PlaneLinkRelay::HandshakeIn(int client) const {
  const auto deadline = std::chrono::steady_clock::now() + kHandshakeTimeout;
  const std::string challenge = ComputeSha256Hex(RandomTokenBase64(32));
  std::string proof;
  return plane_link::SendLine(client, std::string(kHello) + challenge + "\n", deadline) &&
         plane_link::ReadLine(client, &proof, deadline) &&
         ProofMatches(options_.key, challenge, proof);
}

bool PlaneLinkRelay::HandshakeOut(int upstream) const {
  const auto deadline = std::chrono::steady_clock::now() + kHandshakeTimeout;
  std::string hello;
  if (!plane_link::ReadLine(upstream, &hello, deadline) || !hello.starts_with(kHello)) {
    return false;
  }
  const std::string challenge = hello.substr(std::strlen(kHello));
  return !challenge.empty() &&
         plane_link::SendLine(upstream, Proof(options_.key, challenge) + "\n", deadline);
}

void PlaneLinkRelay::Serve(int client) {
  const Socket upstream(Connect(options_.target_host, options_.target_port));
  if (upstream.Get() < 0) {
    Log("cannot connect to " + options_.target_host + ":" +
        std::to_string(options_.target_port));
    return;
  }
  if (options_.mode == Mode::Out && !HandshakeOut(upstream.Get())) {
    refused_connections_.fetch_add(1);
    Log("the link-in service of " + options_.target_host + " refused the handshake");
    return;
  }
  relayed_connections_.fetch_add(1);
  Pipe(client, upstream.Get());
}

int PlaneLinkRelay::Run() {
  if (options_.key.empty()) {
    Log("NAIM_PLANE_LINK_KEY is empty");
    return 2;
  }
  signal(SIGPIPE, SIG_IGN);
  const int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  const int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  address.sin_port = htons(static_cast<std::uint16_t>(options_.listen_port));
  if (listener < 0 ||
      bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
      listen(listener, 128) != 0) {
    Log("cannot listen on port " + std::to_string(options_.listen_port) + ": " +
        std::strerror(errno));
    return 1;
  }
  std::ofstream(options_.ready_file) << "ready\n";
  Log(std::string(options_.mode == Mode::In ? "link-in" : "link-out") + " listens on port " +
      std::to_string(options_.listen_port) + " for " + options_.target_host + ":" +
      std::to_string(options_.target_port));
  auto last_report = std::chrono::steady_clock::now();
  std::size_t reported_relayed = 0;
  std::size_t reported_refused = 0;
  while (true) {
    pollfd item{listener, POLLIN, 0};
    const int ready = poll(&item, 1, 60000);
    if (ready > 0) {
      const int client = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
      if (client >= 0) {
        const bool incoming = options_.mode == Mode::In;
        // Refuse excess work before creating a thread. Incoming peers hold
        // only a handshake slot until they prove they have the link key.
        auto slot = incoming
            ? TryConnectionSlot(pending_handshakes_, options_.max_pending_handshakes)
            : TryConnectionSlot(active_connections_, options_.max_connections);
        if (!slot) {
          close(client);
          refused_connections_.fetch_add(1);
        } else {
          try {
            std::thread([this, client, incoming, slot = std::move(slot)]() mutable {
              const Socket peer(client);
              try {
                if (incoming) {
                  if (!HandshakeIn(peer.Get())) {
                    refused_connections_.fetch_add(1);
                    return;
                  }
                  slot = TryConnectionSlot(active_connections_, options_.max_connections);
                  if (!slot) {
                    refused_connections_.fetch_add(1);
                    return;
                  }
                }
                Serve(peer.Get());
              } catch (const std::exception&) {
                refused_connections_.fetch_add(1);
              }
            }).detach();
          } catch (const std::system_error&) {
            close(client);
            refused_connections_.fetch_add(1);
          }
        }
      }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - last_report >= std::chrono::seconds(60)) {
      const std::size_t relayed = relayed_connections_.load();
      const std::size_t refused = refused_connections_.load();
      if (relayed != reported_relayed || refused != reported_refused) {
        Log("connections relayed=" + std::to_string(relayed - reported_relayed) +
            " refused=" + std::to_string(refused - reported_refused) +
            " active=" + std::to_string(active_connections_.load()) +
            " pending=" + std::to_string(pending_handshakes_.load()) + " in the last minute");
        reported_relayed = relayed;
        reported_refused = refused;
      }
      last_report = now;
    }
  }
}

}  // namespace naim::infer
