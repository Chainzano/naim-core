#include "naim/client/controller_address.h"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <memory>
#include <regex>

#include "naim/client/client_request_error.h"

namespace naim::client {

ControllerAddress::ControllerAddress(const std::string& address, int default_http_port) {
  const auto text = address.contains("://") ? address : "http://" + address;
  const std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url(curl_url(), curl_url_cleanup);
  const bool valid =
      url && !text.contains('\0') && text.find_first_of("?#\\") == std::string::npos &&
      curl_url_set(url.get(), CURLUPART_URL, text.c_str(), CURLU_DISALLOW_USER) == CURLUE_OK;
  char* normal = nullptr;
  if (!valid || curl_url_get(url.get(), CURLUPART_URL, &normal, 0) != CURLUE_OK) {
    throw ClientRequestError(
        "The controller address is not valid. Use http://host:port or https://host, without a "
        "user name, a query or a fragment.");
  }
  base_ = std::unique_ptr<char, decltype(&curl_free)>(normal, curl_free).get();
  if (!base_.starts_with("http://") && !base_.starts_with("https://")) {
    throw ClientRequestError("The controller address must start with http:// or https://.");
  }
  // A wrong scheme, for example "https//host" or "https:/host", is a host name
  // for libcurl. The credential would go to the host "https".
  static const std::regex kSchemeAsHost(R"(https?://https?\.*(:\d*)?/.*)", std::regex::icase);
  if (std::regex_match(base_, kSchemeAsHost)) {
    throw ClientRequestError(
        "The controller address has a wrong scheme. Use http://host:port or https://host.");
  }
  if (default_http_port != 0 && !UsesTls()) {
    char* port = nullptr;
    const auto port_result = curl_url_get(url.get(), CURLUPART_PORT, &port, 0);
    const std::unique_ptr<char, decltype(&curl_free)> existing_port(port, curl_free);
    if (port_result == CURLUE_NO_PORT) {
      if (curl_url_set(url.get(), CURLUPART_PORT, std::to_string(default_http_port).c_str(), 0) !=
              CURLUE_OK ||
          curl_url_get(url.get(), CURLUPART_URL, &normal, 0) != CURLUE_OK) {
        throw ClientRequestError("Cannot set the HTTP port of the controller.");
      }
      base_ = std::unique_ptr<char, decltype(&curl_free)>(normal, curl_free).get();
    }
  }
  base_.erase(base_.find_last_not_of('/') + 1);
  char* host = nullptr;
  if (curl_url_get(url.get(), CURLUPART_HOST, &host, 0) == CURLUE_OK) {
    host_ = std::unique_ptr<char, decltype(&curl_free)>(host, curl_free).get();
  }
  std::erase_if(host_, [](const char letter) { return letter == '[' || letter == ']'; });
  std::ranges::transform(host_, host_.begin(), [](const unsigned char letter) {
    return static_cast<char>(std::tolower(letter));
  });
}

std::string ControllerAddress::Url(const std::string& target) const { return base_ + target; }

}  // namespace naim::client
