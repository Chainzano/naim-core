#include "naim/control/interaction/interaction_dispatch_queue.h"
#include <array>
#include <chrono>
#include <curl/curl.h>
#include <future>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <thread>

namespace {
using namespace naim::controller;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
// The relay accepts synthetic input only. Production credentials stay on GPU01.
constexpr const char *endpoint = "http://127.0.0.1:38398/api/v1/planes/"
                                 "synthetic/interaction/chat/completions";
size_t Discard(char *, size_t size, size_t count, void *) {
  return size * count;
}
void Generate(bool interactive) {
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                           curl_easy_cleanup);
  if (!curl)
    throw std::runtime_error("Cannot create the benchmark transport");
  curl_slist *raw = nullptr;
  for (const auto *header :
       {"Content-Type: application/json",
        "Authorization: Bearer synthetic-interactive-owner"})
    raw = curl_slist_append(raw, header);
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
      raw, curl_slist_free_all);
  const auto body =
      Json{{"context_mode", "provided_only"},
           {"store", false},
           {"web_lookup_disabled", true},
           {"max_tokens", interactive ? 8 : 192},
           {"temperature", 0},
           {"stream", false},
           {"messages",
            Json::array(
                {{{"role", "user"},
                  {"content",
                   interactive ? "Reply exactly OK."
                               : "Write a numbered list of 100 different test "
                                 "items. Each item must have ten words. Start "
                                 "now and continue the list."}}})}}
          .dump();
  curl_easy_setopt(curl.get(), CURLOPT_URL, endpoint);
  curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
  curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.c_str());
  curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE,
                   static_cast<long>(body.size()));
  curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, Discard);
  curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, 125000L);
  curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 5000L);
  curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
  const auto result = curl_easy_perform(curl.get());
  long status = 0;
  curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
  if (result != CURLE_OK || status != 200)
    throw std::runtime_error(
        "Synthetic generation failed: transport=" + std::to_string(result) +
        ", status=" + std::to_string(status));
}
void WaitPending(const InteractionDispatchQueue &queue, std::size_t count) {
  const auto end = Clock::now() + std::chrono::seconds(5);
  while (queue.Pending() != count && Clock::now() < end)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  if (queue.Pending() != count)
    throw std::runtime_error("The benchmark handshake expired");
}
Json Trial(InteractionDispatchMode mode) {
  InteractionDispatchQueue queue(mode);
  auto active = queue.Acquire(InteractionRequestClass::Background, Clock::now() + std::chrono::seconds(180));
  auto background = std::async(std::launch::async, [&] {
    auto permit =
        queue.Acquire(InteractionRequestClass::Background, Clock::now() + std::chrono::seconds(180));
    Generate(false);
  });
  WaitPending(queue, 1);
  auto interactive = std::async(std::launch::async, [&] {
    const auto start = Clock::now();
    auto permit = queue.Acquire(InteractionRequestClass::Interactive, start + std::chrono::seconds(180));
    Generate(true);
    return Json{
        {"queueWaitMs", permit->wait_ms()},
        {"totalMs", std::chrono::duration_cast<std::chrono::milliseconds>(
                        Clock::now() - start)
                        .count()}};
  });
  WaitPending(queue, 2);
  try {
    Generate(
        false); // An active generation must complete; it is never preempted.
  } catch (...) {
    active->Release();
    throw;
  }
  active->Release();
  const auto result = interactive.get();
  background.get();
  return result;
}
} // namespace
int main() try {
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
    throw std::runtime_error("Cannot initialize the benchmark transport");
  for (int sample = 0; sample < 10; ++sample)
    for (const auto mode :
         sample % 2
             ? std::array{InteractionDispatchMode::InteractivePriority,
                          InteractionDispatchMode::Fifo}
             : std::array{InteractionDispatchMode::Fifo,
                          InteractionDispatchMode::InteractivePriority}) {
      auto result = Trial(mode);
      result["sample"] = sample + 1;
      result["mode"] = mode == InteractionDispatchMode::Fifo
                           ? "fifo"
                           : "interactive_priority";
      std::cout << result.dump() << std::endl;
    }
  curl_global_cleanup();
  return 0;
} catch (const std::exception &error) {
  std::cerr << error.what() << '\n';
  curl_global_cleanup();
  return 1;
}
