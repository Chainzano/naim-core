#include "naim/control/training/training_controller_transport.h"

#include <curl/curl.h>
#include <algorithm>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace naim::controller {
namespace {
constexpr std::size_t Maximum = 6 * 1024 * 1024;
void Initialize() {
  static std::once_flag once;
  std::call_once(once, [] {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
      throw std::runtime_error("Controller link transport is unavailable.");
  });
}
std::string Part(CURLU *url, CURLUPart part) {
  char *text = nullptr;
  if (curl_url_get(url, part, &text, 0) != CURLUE_OK)
    return {};
  const std::unique_ptr<char, decltype(&curl_free)> owned(text, curl_free);
  return text;
}
std::size_t Receive(char *bytes, std::size_t size, std::size_t count,
                    void *data) {
  auto &output = *static_cast<std::string *>(data);
  if (size && count > std::numeric_limits<std::size_t>::max() / size)
    return 0;
  const auto length = size * count;
  if (length > Maximum - output.size())
    return 0;
  try {
    output.append(bytes, length);
  } catch (...) {
    return 0;
  }
  return length;
}
} // namespace

std::string TrainingControllerEndpoint(const std::string &endpoint) {
  Initialize();
  std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url(curl_url(),
                                                          curl_url_cleanup);
  if (!url || endpoint.empty() || endpoint.size() > 2048 ||
      endpoint.find_first_of("?#\r\n\t") != std::string::npos ||
      curl_url_set(url.get(), CURLUPART_URL, endpoint.c_str(),
                   CURLU_DISALLOW_USER) != CURLUE_OK ||
      (Part(url.get(), CURLUPART_SCHEME) != "http" &&
       Part(url.get(), CURLUPART_SCHEME) != "https") ||
      Part(url.get(), CURLUPART_HOST).empty())
    throw std::invalid_argument("Use an HTTP or HTTPS controller address "
                                "without credentials, query or fragment.");
  auto result = Part(url.get(), CURLUPART_URL);
  while (result.ends_with('/'))
    result.pop_back();
  return result;
}

nlohmann::json
SendTrainingControllerLinkMessage(const std::string &endpoint,
                                  const nlohmann::json &envelope) {
  return SendControllerPeerMessage(endpoint,
                                   "/api/v1/training/controller-links/exchange",
                                   envelope);
}

nlohmann::json SendControllerPeerMessage(const std::string &endpoint,
                                          const std::string &path,
                                          const nlohmann::json &envelope,
                                          long timeout_ms) {
  if (timeout_ms < 1 || timeout_ms > 20000)
    throw std::invalid_argument("Use a bounded controller exchange timeout.");
  if (path != "/api/v1/training/controller-links/exchange" &&
      path != "/api/v1/delegation/exchange")
    throw std::invalid_argument("Use a registered controller exchange path.");
  const auto url = TrainingControllerEndpoint(endpoint) + path;
  const auto request = envelope.dump();
  if (request.size() > Maximum)
    throw std::invalid_argument("The controller link request is too large.");
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> client(curl_easy_init(),
                                                             curl_easy_cleanup);
  if (!client)
    throw std::runtime_error("Controller link transport is unavailable.");
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
      curl_slist_append(nullptr, "Content-Type: application/json"),
      curl_slist_free_all);
  if (!headers)
    throw std::runtime_error("Controller link headers are unavailable.");
  std::string response;
#define LINK_OPTION(option, value)                                             \
  if (curl_easy_setopt(client.get(), option, value) != CURLE_OK)               \
  throw std::runtime_error("Cannot configure controller link transport.")
  LINK_OPTION(CURLOPT_URL, url.c_str());
  LINK_OPTION(CURLOPT_POST, 1L);
  LINK_OPTION(CURLOPT_POSTFIELDS, request.c_str());
  LINK_OPTION(CURLOPT_POSTFIELDSIZE_LARGE,
              static_cast<curl_off_t>(request.size()));
  LINK_OPTION(CURLOPT_HTTPHEADER, headers.get());
  LINK_OPTION(CURLOPT_CONNECTTIMEOUT_MS, std::min(5000L, timeout_ms));
  LINK_OPTION(CURLOPT_TIMEOUT_MS, timeout_ms);
  LINK_OPTION(CURLOPT_NOSIGNAL, 1L);
  LINK_OPTION(CURLOPT_FOLLOWLOCATION, 0L);
  LINK_OPTION(CURLOPT_PROXY, "");
  LINK_OPTION(CURLOPT_PROTOCOLS_STR, "http,https");
  LINK_OPTION(CURLOPT_SSL_VERIFYPEER, 1L);
  LINK_OPTION(CURLOPT_SSL_VERIFYHOST, 2L);
  LINK_OPTION(CURLOPT_WRITEFUNCTION, Receive);
  LINK_OPTION(CURLOPT_WRITEDATA, &response);
#undef LINK_OPTION
  const auto result = curl_easy_perform(client.get());
  long status = 0;
  curl_easy_getinfo(client.get(), CURLINFO_RESPONSE_CODE, &status);
  if (result != CURLE_OK || status != 200)
    throw std::runtime_error(
        "The approved controller did not return a complete link response.");
  return nlohmann::json::parse(response);
}
} // namespace naim::controller
