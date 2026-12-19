#include "naim/api/office/plane_office_stream_server.h"

#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include "default_settings.h"
#include "naim/core/platform_compat.h"

#if !defined(_WIN32)
#include <sys/socket.h>
#endif

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

}  // namespace

// The stream of an unknown plane: the SSE headers, the first comment, one
// error frame, and the end of the connection.
int plane_office_stream_server_tests() {
#if !defined(_WIN32)
  const auto db_path = std::filesystem::temp_directory_path() /
                       ("naim-plane-office-stream-server-tests-" + std::to_string(getpid()) +
                        ".sqlite");
  std::filesystem::remove(db_path);
  int sockets[2];
  Expect(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "no socket pair");
  naim::controller::PlaneOfficeStreamServer::Serve(
      sockets[0], db_path.string(), naim::test::kDefaultSettings.control.node_names, "alpha", 7);
  std::string text;
  char buffer[4096];
  for (;;) {
    const auto count = recv(sockets[1], buffer, sizeof(buffer), 0);
    if (count <= 0) {
      break;
    }
    text.append(buffer, static_cast<std::size_t>(count));
  }
  close(sockets[1]);
  std::filesystem::remove(db_path);
  Expect(text.starts_with("HTTP/1.1 200") &&
             text.find("text/event-stream") != std::string::npos,
         "the stream must start with the SSE headers");
  Expect(text.find(": office connected") != std::string::npos,
         "the stream must send the first comment");
  Expect(text.find("id: 7\nevent: office.error\n") != std::string::npos &&
             text.find(R"({"error":"plane_not_found","status":404})") != std::string::npos,
         "the stream must send the refusal of the controller as an error frame: " + text);
#endif
  std::cout << "Plane office stream server: the frames of an unknown plane passed\n";
  return 0;
}
