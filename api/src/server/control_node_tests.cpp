#include "naim/api/server/control_node.h"

#include <chrono>
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>

#include "local_server_test_support.h"
#include "naim/http/controller_http_transport.h"

namespace {

using namespace std::chrono_literals;
using naim::controller::ControlNode;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("control_node_tests: " + message);
  }
}

bool Answers(int port) {
  try {
    const auto target = ParseControllerEndpointTarget("http://127.0.0.1:" + std::to_string(port));
    return SendControllerHttpRequest(target, "GET", "/health", {}, {}, 1000).status_code == 200;
  } catch (const std::exception&) {
    return false;
  }
}

// Another thread ends the server, and the same process can start it again.
void TestStop(const std::filesystem::path& folder, bool skills_factory) {
  const int port = naim::test::LocalSocket::FreePort();
  const ControlNode node({.db_path = (folder / "controller.sqlite").string(),
                          .artifacts_root = (folder / "artifacts").string(),
                          .listen_port = port});
  std::stop_source stop;
  auto served = std::async(std::launch::async, [&] {
    return skills_factory ? node.ServeSkillsFactory(stop.get_token())
                          : node.Serve(stop.get_token());
  });
  bool answered = false;
  for (int step = 0; step < 100 && !answered; ++step) {
    if (served.wait_for(100ms) == std::future_status::ready) {
      break;
    }
    answered = Answers(port);
  }
  // A client without a request does not delay the stop.
  const naim::test::LocalSocket idle;
  Expect(!answered || idle.Connect(port), "no connection");
  stop.request_stop();
  Expect(served.wait_for(ControlNode::kStopLimit) == std::future_status::ready,
         "the server does not stop in its time");
  Expect(served.get() == 0 && answered, "the server did not work");
  Expect(!Answers(port), "the server answers after the stop");
}

}  // namespace

int control_node_tests() {
  const naim::test::TemporaryFolder folder;
  std::filesystem::create_directories(folder.Path() / "artifacts");
  TestStop(folder.Path(), false);
  TestStop(folder.Path(), false);
  TestStop(folder.Path(), true);
  std::cout << "control node tests passed\n";
  return 0;
}
