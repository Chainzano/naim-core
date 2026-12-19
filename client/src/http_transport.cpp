#include "naim/client/http_transport.h"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "naim/client/client_transport_error.h"

namespace naim::client {

HttpTransport::HttpTransport(ControllerAddress address, ClientOptions options)
    : address_(std::move(address)), options_(std::move(options)) {
  Initialize();
}

ClientResponse HttpTransport::Send(const HttpCall& call,
                                   const ClientCredentials& credentials) const {
  const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                                 curl_easy_cleanup);
  // Without "Expect:" libcurl waits before it sends a large body.
  std::vector<std::string> lines{"Accept: application/json", "Expect:"};
  if (call.method != "GET") {
    // Some routes need this type also for a request without a body.
    lines.push_back("Content-Type: application/json");
  }
  if (const auto& header = credentials.Header()) {
    lines.push_back(header->first + ": " + header->second);
  }
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr,
                                                                      curl_slist_free_all);
  bool ready = curl != nullptr;
  for (const auto& line : lines) {
    // The function gives nullptr without a change of the list.
    auto* longer = curl_slist_append(headers.get(), line.c_str());
    ready = ready && longer != nullptr;
    if (longer != nullptr) {
      static_cast<void>(headers.release());
      headers.reset(longer);
    }
  }

  Transfer transfer{.response = {}, .limit = options_.max_response_bytes};
  const auto set = [&](CURLoption option, auto value) {
    ready = ready && curl_easy_setopt(curl.get(), option, value) == CURLE_OK;
  };
  const auto url = address_.Url(call.target);
  set(CURLOPT_URL, url.c_str());
  set(CURLOPT_PROTOCOLS_STR, "http,https");
  set(CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
  set(CURLOPT_FOLLOWLOCATION, 0L);
  set(CURLOPT_PROXY, "");
  set(CURLOPT_SSL_VERIFYPEER, 1L);
  set(CURLOPT_SSL_VERIFYHOST, 2L);
  if (!options_.ca_file.empty()) {
    set(CURLOPT_CAINFO, options_.ca_file.c_str());
  }
  set(CURLOPT_NOSIGNAL, 1L);
  // Finds a controller that is gone while the client waits without a limit.
  set(CURLOPT_TCP_KEEPALIVE, 1L);
  set(CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(options_.connect_timeout.count()));
  set(CURLOPT_TIMEOUT_MS, static_cast<long>(options_.timeout.count()));
  set(CURLOPT_HTTPHEADER, headers.get());
  if (call.method == "GET") {
    set(CURLOPT_HTTPGET, 1L);
  } else {
    // A request without a body says that its length is 0.
    const auto& body = call.body ? *call.body : std::string{};
    set(CURLOPT_POST, 1L);
    set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    set(CURLOPT_COPYPOSTFIELDS, body.c_str());
  }
  set(CURLOPT_CUSTOMREQUEST, call.method.c_str());
  set(CURLOPT_HEADERFUNCTION, &ReceiveHeader);
  set(CURLOPT_HEADERDATA, static_cast<void*>(&transfer));
  set(CURLOPT_WRITEFUNCTION, &ReceiveBody);
  set(CURLOPT_WRITEDATA, static_cast<void*>(&transfer));
  if (!ready) {
    throw ClientTransportError("Cannot prepare the request to the controller.");
  }

  const auto result = curl_easy_perform(curl.get());
  if (transfer.too_large) {
    throw ClientTransportError("The answer of the controller is larger than the limit.");
  }
  if (result != CURLE_OK) {
    throw ClientTransportError(std::string("The controller gave no complete answer: ") +
                               curl_easy_strerror(result) + ".");
  }
  long status = 0;
  curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
  if (status >= 300 && status < 400 && status != 304) {
    throw ClientTransportError("The controller address gives a redirect (HTTP status " +
                               std::to_string(status) +
                               "). The client does not follow it. Use the final address.");
  }
  transfer.response.status = static_cast<int>(status);
  return std::move(transfer.response);
}

void HttpTransport::Initialize() {
  static std::once_flag once;
  std::call_once(once, [] {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
      throw ClientTransportError("Cannot start the HTTP client.");
    }
  });
}

std::size_t HttpTransport::ReceiveHeader(char* bytes, std::size_t size, std::size_t count,
                                         void* data) {
  auto& headers = static_cast<Transfer*>(data)->response.headers;
  const std::string_view line(bytes, size * count);
  try {
    if (line.starts_with("HTTP/")) {
      // The headers before were those of an interim answer.
      headers.clear();
    } else if (const auto colon = line.find(':'); colon != std::string_view::npos) {
      std::string name(line.substr(0, colon));
      std::ranges::transform(name, name.begin(), [](const unsigned char letter) {
        return static_cast<char>(std::tolower(letter));
      });
      const auto first = line.find_first_not_of(" \t", colon + 1);
      const auto last = line.find_last_not_of(" \t\r\n");
      headers[name] = first <= last ? line.substr(first, last - first + 1) : "";
    }
  } catch (const std::exception&) {
    return 0;
  }
  return line.size();
}

std::size_t HttpTransport::ReceiveBody(char* bytes, std::size_t size, std::size_t count,
                                       void* data) {
  auto& transfer = *static_cast<Transfer*>(data);
  const auto length = size * count;
  if (length > transfer.limit - transfer.response.body.size()) {
    transfer.too_large = true;
    return 0;
  }
  try {
    transfer.response.body.append(bytes, length);
  } catch (const std::exception&) {
    return 0;
  }
  return length;
}

}  // namespace naim::client
