#pragma once

#include <atomic>
#include <cstddef>
#include <string>

namespace naim::infer {

// The TCP relay of a plane link (see naim::PlaneLinkSpec). The gateway infer
// calls a llama.cpp replica on another node through two relays:
//
//   gateway infer -> link-out (gateway node) -> link-in (replica node) -> replica
//
// For each connection, link-in sends a random challenge and link-out answers
// with the HMAC-SHA256 of the challenge with the plane link key. Only then
// link-in connects to the replica. The relay authenticates the link; it does
// not encrypt the stream, so the link address must be on the private network
// of the hosts (for example WireGuard).
class PlaneLinkRelay final {
 public:
  enum class Mode { In, Out };

  struct Options {
    Mode mode = Mode::Out;
    int listen_port = 0;
    std::string target_host;
    int target_port = 0;
    std::string key;
    std::size_t max_connections = 64;
    std::string ready_file = "/tmp/naim-ready";
    std::size_t max_pending_handshakes = 16;
  };

  explicit PlaneLinkRelay(Options options);

  // Listens and relays until the process stops. Returns a non-zero code when
  // the relay cannot start.
  int Run();

  // The answer of link-out to a challenge.
  static std::string Proof(const std::string& key, const std::string& challenge);
  // Compares in constant time.
  static bool ProofMatches(const std::string& key, const std::string& challenge,
                           const std::string& proof);
  // Copies the bytes in both directions until both sides close. A closed side
  // closes the write side of the other socket (half-close).
  static void Pipe(int first, int second);
  // Parses "<host>:<port>". Throws on a wrong value.
  static void ParseTarget(const std::string& value, std::string* host, int* port);
  // Parses the arguments of naim-plane-link:
  //   <in|out> --listen-port <port> --target <host>:<port>
  // The key is not an argument (see NAIM_PLANE_LINK_KEY). Throws on a wrong value.
  static Options ParseArguments(int argc, const char* const* argv);

 private:
  void Serve(int client);
  bool HandshakeIn(int client) const;
  bool HandshakeOut(int upstream) const;

  Options options_;
  std::atomic<std::size_t> active_connections_{0};
  std::atomic<std::size_t> pending_handshakes_{0};
  std::atomic<std::size_t> relayed_connections_{0};
  std::atomic<std::size_t> refused_connections_{0};
};

}  // namespace naim::infer
