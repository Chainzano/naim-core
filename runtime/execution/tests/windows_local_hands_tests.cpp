#include "naim/execution/detail/windows_support.h"
#include "naim/execution/local_hands.h"
#include <atomic>
#include <iostream>
#include <stdexcept>
#include <thread>
using namespace naim::execution;
using namespace std::chrono_literals;
namespace win = naim::execution::detail::windows;
namespace {
void expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class F> void rejects(F action, const char *message) {
  try {
    action();
  } catch (const std::exception &) {
    return;
  }
  throw std::runtime_error(message);
}
void check(const std::filesystem::path &root) {
  std::atomic<unsigned> effects{0};
  LocalHandsLimits limits;
  limits.frame_timeout = 200ms;
  limits.workers = 1;
  limits.blocking_workers = 1;
  LocalHandsServer server(
      root / "rpc", win::current_user_sid(), "fixture-binding",
      [&](const std::string &operation, const Json &argument) {
        if (operation == "effect") {
          ++effects;
          std::this_thread::sleep_for(100ms);
        }
        if (operation == "process_wait")
          std::this_thread::sleep_for(150ms);
        return argument;
      },
      limits);
  LocalHandsClient client(root / "rpc", win::current_user_sid(),
                          "fixture-binding");
  expect(client.Call("echo", {{"value", "Привет\r\n"}}, 2s).at("value") ==
             "Привет\r\n",
         "The private channel changed exact bytes");
  rejects(
      [&] {
        LocalHandsClient wrong(root / "rpc", 0, "wrong-binding");
        wrong.Call("effect", Json::object(), 500ms);
      },
      "Another binding reached dispatch");
  expect(effects == 0, "A wrong binding executed an effect");
  rejects([&] { client.Call("effect", Json::object(), 20ms); },
          "A short observation did not expire");
  std::this_thread::sleep_for(150ms);
  expect(effects == 1,
         "An expired observation replayed or cancelled its admitted effect");
  std::jthread blocking(
      [&] { client.Call("process_wait", Json::object(), 2s); });
  std::this_thread::sleep_for(20ms);
  const auto started = std::chrono::steady_clock::now();
  client.Call("echo", Json::object(), 100ms);
  expect(std::chrono::steady_clock::now() - started < 100ms,
         "A process wait blocked owner control calls");
  blocking.join();
  LocalHandsClient small(root / "rpc", 0, "fixture-binding", 64);
  rejects([&] { small.Call("echo", {{"text", std::string(1000, 'x')}}, 1s); },
          "The channel ignored its frame bound");
  rejects(
      [&] {
        LocalHandsServer duplicate(
            root / "rpc", 0, "fixture-binding",
            [](const auto &, const auto &) { return Json::object(); });
      },
      "A second server took the live endpoint");
  std::cout << "Windows IPC: SID, binding, exact bytes, frame bound, deadline, "
               "separate wait pool and endpoint lease PASS\n";
}
} // namespace
int main() {
  const auto root = std::filesystem::temp_directory_path() /
                    ("naim-windows-ipc-" + win::nonce());
  try {
    win::private_directory(root);
    check(root);
    std::filesystem::remove_all(root);
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    return 1;
  }
}
