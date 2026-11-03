#define WIN32_LEAN_AND_MEAN
#include <cstdio>
#include <string>
#include <windows.h>
#include <winsock2.h>

int wmain(int argc, wchar_t **argv) {
  if (argc < 2)
    return 90;
  const std::wstring mode = argv[1];
  if (mode == L"connect" && argc == 3) {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data))
      return 91;
    const auto connection = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    endpoint.sin_port = htons(static_cast<unsigned short>(std::stoi(argv[2])));
    bool connected = false;
    int error = 0;
    if (connection != INVALID_SOCKET) {
      u_long nonblocking = 1;
      if (ioctlsocket(connection, FIONBIO, &nonblocking))
        return 96;
      connected = connect(connection, reinterpret_cast<sockaddr *>(&endpoint),
                          sizeof(endpoint)) == 0;
      error = connected ? 0 : WSAGetLastError();
      if (!connected && error == WSAEWOULDBLOCK) {
        fd_set writable, failed;
        FD_ZERO(&writable);
        FD_ZERO(&failed);
        FD_SET(connection, &writable);
        FD_SET(connection, &failed);
        timeval timeout{1, 0};
        const auto ready = select(0, nullptr, &writable, &failed, &timeout);
        int count = sizeof(error);
        if (ready > 0 &&
            getsockopt(connection, SOL_SOCKET, SO_ERROR,
                       reinterpret_cast<char *>(&error), &count) == 0)
          connected = error == 0 && FD_ISSET(connection, &writable);
        else
          error = ready == 0 ? WSAETIMEDOUT : WSAGetLastError();
      }
    }
    if (connection != INVALID_SOCKET)
      closesocket(connection);
    WSACleanup();
    if (connected)
      std::puts("CONNECTED");
    else
      std::printf("DENIED:%d\n", error);
    return connected ? 0 : 5;
  }
  HANDLE token = nullptr;
  DWORD container = 0, size = sizeof(container);
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
    return 92;
  const bool queried =
      GetTokenInformation(token, TokenIsAppContainer, &container, size, &size);
  CloseHandle(token);
  if (!queried || !container)
    return 93;
  if ((mode == L"read" || mode == L"write" || mode == L"pipe") && argc == 3) {
    const auto access = mode == L"read" ? GENERIC_READ : GENERIC_WRITE;
    const auto disposition = mode == L"write" ? CREATE_ALWAYS : OPEN_EXISTING;
    const auto file =
        CreateFileW(argv[2], access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      std::printf("DENIED:%lu\n", GetLastError());
      return 5;
    }
    DWORD count = 0;
    char bytes[64]{};
    const bool completed =
        mode == L"read" ? ReadFile(file, bytes, sizeof(bytes), &count, nullptr)
                        : WriteFile(file, "task", 4, &count, nullptr);
    CloseHandle(file);
    if (!completed)
      return 94;
    if (mode == L"read")
      std::fwrite(bytes, 1, count, stdout);
    else
      std::puts("WRITTEN");
    return 0;
  }
  return 95;
}
