#pragma once

#include <climits>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>
#include <ctime>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <process.h>

using pid_t = intptr_t;
using ssize_t = SSIZE_T;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace naim::platform {

#if defined(_WIN32)
using SocketHandle = SOCKET;
using PollFd = WSAPOLLFD;
inline constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
using PollFd = pollfd;
inline constexpr SocketHandle kInvalidSocket = -1;
#endif

inline bool IsSocketValid(const SocketHandle socket_handle) {
  return socket_handle != kInvalidSocket;
}

#if defined(_WIN32)
class SocketRuntime {
 public:
  SocketRuntime() {
    WSADATA data{};
    const int rc = WSAStartup(MAKEWORD(2, 2), &data);
    if (rc != 0) {
      throw std::runtime_error(
          "WSAStartup failed: " + std::to_string(rc));
    }
  }

  ~SocketRuntime() {
    WSACleanup();
  }
};

inline void EnsureSocketsInitialized() {
  static SocketRuntime runtime;
  (void)runtime;
}

inline int CloseSocket(const SocketHandle socket_handle) {
  return closesocket(socket_handle);
}

inline int ShutdownSocket(const SocketHandle socket_handle) {
  return shutdown(socket_handle, SD_BOTH);
}

// Gives another handle of the same socket, or kInvalidSocket.
inline SocketHandle DuplicateSocket(const SocketHandle socket_handle) {
  WSAPROTOCOL_INFOW info{};
  if (WSADuplicateSocketW(socket_handle, GetCurrentProcessId(), &info) != 0) {
    return kInvalidSocket;
  }
  return WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0,
                    WSA_FLAG_OVERLAPPED);
}

inline int Poll(PollFd* fds, const unsigned long count, const int timeout_ms) {
  return WSAPoll(fds, count, timeout_ms);
}

inline int LastSocketErrorCode() {
  return WSAGetLastError();
}

inline bool SetSocketNonBlocking(const SocketHandle socket_handle, bool enabled) {
  u_long mode = enabled ? 1UL : 0UL;
  return ioctlsocket(socket_handle, FIONBIO, &mode) == 0;
}

inline bool ConnectIsInProgress() {
  const int error = WSAGetLastError();
  return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
}

inline bool LastSocketErrorWasInterrupted() {
  return WSAGetLastError() == WSAEINTR;
}

// After each other error, for example too many open sockets or a client that
// left before the accept, a later accept can succeed.
inline bool LastAcceptErrorWasPermanent() {
  const int error = WSAGetLastError();
  return error == WSAEBADF || error == WSAEINVAL || error == WSAENOTSOCK ||
         error == WSAEFAULT || error == WSAEOPNOTSUPP || error == WSANOTINITIALISED;
}

inline std::string LastSocketErrorMessage() {
  const int error = WSAGetLastError();
  char* message = nullptr;
  const DWORD size = FormatMessageA(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr,
      static_cast<DWORD>(error),
      MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
      reinterpret_cast<LPSTR>(&message),
      0,
      nullptr);
  std::string rendered =
      size != 0 && message != nullptr ? std::string(message, size) : ("WSA error " + std::to_string(error));
  if (message != nullptr) {
    LocalFree(message);
  }
  while (!rendered.empty() &&
         (rendered.back() == '\r' || rendered.back() == '\n' || rendered.back() == ' ')) {
    rendered.pop_back();
  }
  return rendered;
}

inline int CurrentProcessId() {
  return static_cast<int>(_getpid());
}

inline bool HasElevatedPrivileges() {
  return false;
}

inline FILE* OpenPipe(const char* command, const char* mode) {
  return _popen(command, mode);
}

inline int ClosePipe(FILE* pipe) {
  return _pclose(pipe);
}

inline std::string ExecutablePath() {
  std::string path(MAX_PATH, '\0');
  while (true) {
    const DWORD size = GetModuleFileNameA(
        nullptr,
        path.data(),
        static_cast<DWORD>(path.size()));
    if (size == 0) {
      return {};
    }
    if (size < path.size() - 1) {
      path.resize(size);
      return path;
    }
    path.resize(path.size() * 2);
  }
}

inline bool GmTime(const std::time_t* time_value, std::tm* output) {
  return gmtime_s(output, time_value) == 0;
}
#else
inline void EnsureSocketsInitialized() {
}

inline int CloseSocket(const SocketHandle socket_handle) {
  return close(socket_handle);
}

inline int ShutdownSocket(const SocketHandle socket_handle) {
  return shutdown(socket_handle, SHUT_RDWR);
}

// Gives another handle of the same socket, or kInvalidSocket.
inline SocketHandle DuplicateSocket(const SocketHandle socket_handle) {
  return fcntl(socket_handle, F_DUPFD_CLOEXEC, 0);
}

inline int Poll(PollFd* fds, const unsigned long count, const int timeout_ms) {
  return poll(fds, count, timeout_ms);
}

inline int LastSocketErrorCode() {
  return errno;
}

inline bool SetSocketNonBlocking(const SocketHandle socket_handle, bool enabled) {
  const int flags = fcntl(socket_handle, F_GETFL, 0);
  if (flags < 0) {
    return false;
  }
  return fcntl(socket_handle, F_SETFL,
               enabled ? flags | O_NONBLOCK : flags & ~O_NONBLOCK) == 0;
}

inline bool ConnectIsInProgress() {
  return errno == EINPROGRESS || errno == EWOULDBLOCK;
}

inline bool LastSocketErrorWasInterrupted() {
  return errno == EINTR;
}

// After each other error, for example too many open files or a client that left
// before the accept, a later accept can succeed.
inline bool LastAcceptErrorWasPermanent() {
  return errno == EBADF || errno == EINVAL || errno == ENOTSOCK || errno == EFAULT;
}

inline std::string LastSocketErrorMessage() {
  return std::strerror(errno);
}

inline int CurrentProcessId() {
  return static_cast<int>(getpid());
}

inline bool HasElevatedPrivileges() {
  return geteuid() == 0;
}

inline FILE* OpenPipe(const char* command, const char* mode) {
  return popen(command, mode);
}

inline int ClosePipe(FILE* pipe) {
  return pclose(pipe);
}

inline std::string ExecutablePath() {
  char buffer[4096];
  const ssize_t size = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
  if (size <= 0) {
    return {};
  }
  buffer[static_cast<std::size_t>(size)] = '\0';
  return std::string(buffer);
}

inline bool GmTime(const std::time_t* time_value, std::tm* output) {
  return gmtime_r(time_value, output) != nullptr;
}
#endif

inline std::time_t TimeGm(std::tm* time_value) {
#if defined(_WIN32)
  return _mkgmtime(time_value);
#else
  return timegm(time_value);
#endif
}

// A connection to a closed local port in the ephemeral port range can get the
// same source port. TCP then connects the socket to itself, and a read waits for
// a peer that does not exist.
inline bool IsSelfConnected(const SocketHandle socket_handle) {
  sockaddr_storage local{};
  sockaddr_storage peer{};
  socklen_t local_size = sizeof(local);
  socklen_t peer_size = sizeof(peer);
  if (getsockname(socket_handle, reinterpret_cast<sockaddr*>(&local), &local_size) != 0 ||
      getpeername(socket_handle, reinterpret_cast<sockaddr*>(&peer), &peer_size) != 0 ||
      local.ss_family != peer.ss_family) {
    return false;
  }
  if (local.ss_family == AF_INET) {
    const auto& left = reinterpret_cast<const sockaddr_in&>(local);
    const auto& right = reinterpret_cast<const sockaddr_in&>(peer);
    return left.sin_port == right.sin_port &&
           left.sin_addr.s_addr == right.sin_addr.s_addr;
  }
  if (local.ss_family == AF_INET6) {
    const auto& left = reinterpret_cast<const sockaddr_in6&>(local);
    const auto& right = reinterpret_cast<const sockaddr_in6&>(peer);
    return left.sin6_port == right.sin6_port &&
           std::memcmp(&left.sin6_addr, &right.sin6_addr, sizeof(left.sin6_addr)) == 0;
  }
  return false;
}

// Winsock accepts an int. A large buffer can require more than one call.
inline auto SocketTransferSize(std::size_t size) {
#if defined(_WIN32)
  return size > INT_MAX ? INT_MAX : static_cast<int>(size);
#else
  return size;
#endif
}

// A signal can interrupt a blocking socket call without closing the connection.
// Retry only EINTR. Timeouts, disconnects and partial writes keep their normal
// results, and the caller retains its existing byte and timeout limits.
inline ssize_t ReceiveSocket(const SocketHandle socket_handle, char *buffer,
                             std::size_t size, int flags = 0) {
  ssize_t result;
  do {
    result = recv(socket_handle, buffer, SocketTransferSize(size), flags);
  } while (result < 0 && LastSocketErrorWasInterrupted());
  return result;
}

// A connection that the other side closed gives an error, and not a signal that
// stops the program.
inline ssize_t SendSocket(const SocketHandle socket_handle, const char *buffer,
                          std::size_t size, int flags = 0) {
#if defined(MSG_NOSIGNAL)
  flags |= MSG_NOSIGNAL;
#endif
  ssize_t result;
  do {
    result = send(socket_handle, buffer, SocketTransferSize(size), flags);
  } while (result < 0 && LastSocketErrorWasInterrupted());
  return result;
}

}  // namespace naim::platform
