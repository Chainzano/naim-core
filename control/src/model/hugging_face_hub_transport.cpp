#include "naim/control/model/hugging_face_hub_transport.h"

#include <curl/curl.h>

#include <memory>
#include <mutex>
#include <new>
#include <semaphore>
#include <stdexcept>

namespace naim::controller {
namespace {

constexpr const char* kOrigin = "https://huggingface.co";
constexpr std::size_t kMaxAnswerBytes = 8 * 1024 * 1024;
constexpr long kConnectTimeoutMs = 5000;
constexpr long kTimeoutMs = 10000;
constexpr int kMaxRequests = 4;

}  // namespace

void HuggingFaceHubTransport::Initialize() {
  static std::once_flag once;
  std::call_once(once, [] {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
      throw std::runtime_error("The Hugging Face transport is unavailable.");
    }
  });
}

std::size_t HuggingFaceHubTransport::Receive(char* bytes, std::size_t size, std::size_t count,
                                             void* output) {
  auto& body = *static_cast<std::string*>(output);
  // libcurl gives size 1. A result other than the count stops the transfer.
  if (size != 1 || count > kMaxAnswerBytes - body.size()) {
    return 0;
  }
  try {
    body.append(bytes, count);
  } catch (const std::bad_alloc&) {
    return 0;
  }
  return count;
}

std::string HuggingFaceHubTransport::Encode(const std::string& value) {
  Initialize();
  const std::unique_ptr<char, decltype(&curl_free)> encoded(
      curl_easy_escape(nullptr, value.c_str(), static_cast<int>(value.size())), curl_free);
  if (!encoded) {
    throw std::runtime_error("The value cannot be a part of an address.");
  }
  return encoded.get();
}

HttpResponse HuggingFaceHubTransport::Get(const std::string& path) {
  Initialize();
  const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> client(curl_easy_init(),
                                                                   curl_easy_cleanup);
  if (!client) {
    throw std::runtime_error("The Hugging Face transport is unavailable.");
  }
  using Slots = std::counting_semaphore<kMaxRequests>;
  static Slots slots(kMaxRequests);
  if (!slots.try_acquire()) {
    throw std::runtime_error("Too many Hugging Face requests run now. Try again.");
  }
  const std::unique_ptr<Slots, void (*)(Slots*)> slot(&slots, [](Slots* used) { used->release(); });
  const std::string url = kOrigin + path;
  HttpResponse answer;
  const auto set = [&](CURLoption option, auto value) {
    if (curl_easy_setopt(client.get(), option, value) != CURLE_OK) {
      throw std::runtime_error("The Hugging Face transport cannot be configured.");
    }
  };
  set(CURLOPT_URL, url.c_str());
  set(CURLOPT_PROTOCOLS_STR, "https");
  set(CURLOPT_PATH_AS_IS, 1L);
  set(CURLOPT_FOLLOWLOCATION, 0L);
  set(CURLOPT_SSL_VERIFYPEER, 1L);
  set(CURLOPT_SSL_VERIFYHOST, 2L);
  set(CURLOPT_CONNECTTIMEOUT_MS, kConnectTimeoutMs);
  set(CURLOPT_TIMEOUT_MS, kTimeoutMs);
  set(CURLOPT_NOSIGNAL, 1L);
  set(CURLOPT_USERAGENT, "naim-controller");
  set(CURLOPT_WRITEFUNCTION, &HuggingFaceHubTransport::Receive);
  set(CURLOPT_WRITEDATA, &answer.body);
  const auto result = curl_easy_perform(client.get());
  if (result == CURLE_WRITE_ERROR) {
    throw std::runtime_error("The repository has too many files for a check");
  }
  if (result != CURLE_OK) {
    throw std::runtime_error(std::string("The Hugging Face request failed: ") +
                             curl_easy_strerror(result));
  }
  long status = 0;
  const char* location = nullptr;
  curl_easy_getinfo(client.get(), CURLINFO_RESPONSE_CODE, &status);
  curl_easy_getinfo(client.get(), CURLINFO_REDIRECT_URL, &location);
  answer.status_code = static_cast<int>(status);
  // libcurl gives the complete address. Keep the path of an address on the same host.
  const std::string target = location == nullptr ? "" : location;
  if (target.starts_with(std::string(kOrigin) + "/")) {
    answer.headers["location"] = target.substr(std::string(kOrigin).size());
  }
  return answer;
}

}  // namespace naim::controller
