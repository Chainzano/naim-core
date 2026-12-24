#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <thread>

#include "naim/core/platform_compat.h"

namespace naim::controller {

// The open connections of one server. Each connection has a thread. No thread
// lives longer than Stop, so a request can use the objects of the server.
class ClientConnections final {
 public:
  using SocketHandle = naim::platform::SocketHandle;

  struct Connection {
    // Another handle of the client socket: the work closes its own handle.
    SocketHandle socket;
    std::string peer;
    // The client sent the complete request.
    bool requested = false;
    bool ended = false;
    std::thread thread;
  };
  using Work = std::function<void(Connection&)>;

  ClientConnections(std::size_t limit, std::size_t pending_per_peer)
      : limit_(limit), pending_per_peer_(pending_per_peer) {}
  ClientConnections(const ClientConnections&) = delete;
  ClientConnections& operator=(const ClientConnections&) = delete;

  // Runs `work` in a thread. The work closes `client` as its last step. If it
  // throws, `client` is still open: the log gets one line, without values of the
  // request, and `client` is closed here. false: there is no space for the
  // connection, and `client` stays open.
  // Use the socket peer before any HTTP headers are available.
  bool Start(SocketHandle client, std::string peer, Work work);
  // The work calls it when it has the complete request.
  void MarkRequested(Connection& connection);
  // Releases the threads that ended.
  void Clean();
  // Closes the connections without a complete request. The other connections get
  // `time`, then it closes them too. Returns when all threads ended. Call it
  // after the last Start.
  void Stop(std::chrono::milliseconds time);

 private:
  void Run(Connection& connection, SocketHandle client, const Work& work);
  static void CloseAfterFailure(SocketHandle client, const std::string& error_type);
  void JoinEnded();
  bool AllEnded() const;

  const std::size_t limit_;
  const std::size_t pending_per_peer_;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::list<Connection> connections_;
};

}  // namespace naim::controller
