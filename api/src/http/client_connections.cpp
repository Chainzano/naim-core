#include "naim/api/http/client_connections.h"

#include <algorithm>
#include <exception>
#include <iostream>
#include <syncstream>
#include <system_error>
#include <typeinfo>
#include <utility>

#include "naim/http/controller_network_manager.h"

namespace naim::controller {

bool ClientConnections::Start(const SocketHandle client, std::string peer, Work work) {
  const std::lock_guard lock(mutex_);
  if (connections_.size() >= limit_) {
    return false;
  }
  // The list is bounded by the global limit. Count under the same lock as
  // MarkRequested and Run so neither path needs a second quota counter.
  const auto pending = std::ranges::count_if(connections_, [&](const Connection& connection) {
    return !connection.requested && !connection.ended && connection.peer == peer;
  });
  if (static_cast<std::size_t>(pending) >= pending_per_peer_) {
    return false;
  }
  const auto socket = naim::platform::DuplicateSocket(client);
  if (!naim::platform::IsSocketValid(socket)) {
    return false;
  }
  auto& connection = connections_.emplace_back(
      Connection{.socket = socket, .peer = std::move(peer), .thread = {}});
  try {
    connection.thread =
        std::thread([this, &connection, client, work = std::move(work)] {
          Run(connection, client, work);
        });
  } catch (const std::system_error&) {
    naim::platform::CloseSocket(socket);
    connections_.pop_back();
    return false;
  }
  return true;
}

void ClientConnections::Run(Connection& connection, const SocketHandle client, const Work& work) {
  try {
    work(connection);
  } catch (const std::exception& error) {
    // The text of the error can have values of the request.
    CloseAfterFailure(client, typeid(error).name());
  } catch (...) {
    CloseAfterFailure(client, "unknown");
  }
  const std::lock_guard lock(mutex_);
  naim::platform::CloseSocket(connection.socket);
  connection.ended = true;
  changed_.notify_all();
}

void ClientConnections::CloseAfterFailure(const SocketHandle client,
                                          const std::string& error_type) {
  std::osyncstream(std::clog) << "controller_connection_failure error_type=" << error_type << '\n';
  ControllerNetworkManager::ShutdownAndCloseSocket(client);
}

void ClientConnections::MarkRequested(Connection& connection) {
  const std::lock_guard lock(mutex_);
  connection.requested = true;
}

void ClientConnections::Clean() {
  const std::lock_guard lock(mutex_);
  JoinEnded();
}

void ClientConnections::Stop(const std::chrono::milliseconds time) {
  std::unique_lock lock(mutex_);
  for (const auto& connection : connections_) {
    if (!connection.ended && !connection.requested) {
      naim::platform::ShutdownSocket(connection.socket);
    }
  }
  if (!changed_.wait_for(lock, time, [this] { return AllEnded(); })) {
    for (const auto& connection : connections_) {
      if (!connection.ended) {
        naim::platform::ShutdownSocket(connection.socket);
      }
    }
    changed_.wait(lock, [this] { return AllEnded(); });
  }
  JoinEnded();
}

// A thread that ended does not need the mutex again.
void ClientConnections::JoinEnded() {
  std::erase_if(connections_, [](Connection& connection) {
    if (connection.ended) {
      connection.thread.join();
    }
    return connection.ended;
  });
}

bool ClientConnections::AllEnded() const {
  return std::ranges::all_of(connections_, &Connection::ended);
}

}  // namespace naim::controller
