#include "naim/client/http_transport.h"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "naim/client/client_transport_error.h"

namespace naim::client {

namespace {

constexpr std::string_view kEventStream = "text/event-stream";
// After the last event the controller saves the chat and closes the connection.
constexpr std::chrono::seconds kCloseTimeout{5};
// CheckProgress has the same types without the header of libcurl.
static_assert(sizeof(curl_off_t) == sizeof(std::int64_t));

ClientTransportFailure Failure(CURLcode result, int status) {
  if (status == 0) {
    switch (result) {
      case CURLE_COULDNT_RESOLVE_HOST:
      case CURLE_COULDNT_CONNECT:
      case CURLE_OPERATION_TIMEDOUT:
      case CURLE_GOT_NOTHING:
      case CURLE_RECV_ERROR:
      case CURLE_SEND_ERROR:
        return ClientTransportFailure::Unavailable;
      default:
        break;
    }
  }
  return ClientTransportFailure::Other;
}

}  // namespace

HttpTransport::HttpTransport(ControllerAddress address, ClientOptions options)
    : address_(std::move(address)), options_(std::move(options)) {
  Initialize();
}

ClientResponse HttpTransport::Send(const HttpCall& call,
                                   const ClientCredentials& credentials) const {
  return Perform(call, credentials,
                 {.limit = options_.max_response_bytes,
                  .idle_timeout = options_.idle_timeout,
                  .stop = options_.stop});
}

ClientResponse HttpTransport::Stream(const HttpCall& call, const ClientCredentials& credentials,
                                     EventHandler& handler) const {
  return Perform(call, credentials,
                 {.limit = options_.max_response_bytes,
                  .handler = &handler,
                  .idle_timeout = options_.stream_idle_timeout,
                  .stop = options_.stop,
                  .last_event = call.last_event});
}

ClientResponse HttpTransport::Perform(const HttpCall& call, const ClientCredentials& credentials,
                                      Transfer transfer) const {
  const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                                 curl_easy_cleanup);
  // Without "Expect:" libcurl waits before it sends a large body.
  const bool stream = transfer.handler != nullptr;
  std::vector<std::string> lines{
      stream ? "Accept: text/event-stream, application/json" : "Accept: application/json",
      "Expect:"};
  if (call.method != "GET") {
    // Some routes need this type also for a request without a body.
    lines.push_back("Content-Type: application/json");
  }
  if (const auto& header = credentials.Header()) {
    lines.push_back(header->first + ": " + header->second);
  }
  if (call.subject_id) {
    lines.push_back("X-Naim-Subject-Id: " + *call.subject_id);
  }
  for (const auto& [name, value] : call.headers) {
    constexpr std::string_view kHeaderNameCharacters =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'*+-.^_`|~";
    if (name.empty() || name.find_first_not_of(kHeaderNameCharacters) != std::string::npos ||
        value.find_first_of("\r\n") != std::string::npos || value.contains('\0')) {
      throw ClientTransportError("The controller request has an invalid header.");
    }
    lines.push_back(name + ": " + value);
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
  set(CURLOPT_NOPROGRESS, 0L);
  set(CURLOPT_XFERINFOFUNCTION, &CheckProgress);
  set(CURLOPT_XFERINFODATA, static_cast<void*>(&transfer));
  if (!stream) {
    auto timeout = options_.timeout;
    if (call.timeout && (timeout.count() == 0 || *call.timeout < timeout)) {
      timeout = *call.timeout;
    }
    set(CURLOPT_TIMEOUT_MS, static_cast<long>(timeout.count()));
  }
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
  if (transfer.error) {
    std::rethrow_exception(transfer.error);
  }
  if (result != CURLE_OK && !transfer.ended && !Complete(transfer)) {
    throw ClientTransportError(std::string("The controller gave no complete answer: ") +
                               curl_easy_strerror(result) + ".",
                               Failure(result, transfer.response.status));
  }
  if (transfer.events && !transfer.ended && !Complete(transfer)) {
    throw ClientTransportError("The stream of the controller ended before its last event.");
  }
  const auto status = transfer.response.status;
  if (status >= 300 && status < 400 && status != 304) {
    throw ClientTransportError("The controller address gives a redirect (HTTP status " +
                               std::to_string(status) +
                               "). The client does not follow it. Use the final address.");
  }
  return std::move(transfer.response);
}

bool HttpTransport::Complete(const Transfer& transfer) {
  return transfer.events && transfer.events->Complete();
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
  auto& transfer = *static_cast<Transfer*>(data);
  auto& response = transfer.response;
  const std::string_view line(bytes, size * count);
  try {
    transfer.last_byte = std::chrono::steady_clock::now();
    if (line.starts_with("HTTP/")) {
      // The headers before were those of an interim answer.
      response.headers.clear();
      const auto status = line.substr(std::min(line.find(' '), line.size()));
      response.status = std::atoi(std::string(status).c_str());
    } else if (const auto colon = line.find(':'); colon != std::string_view::npos) {
      std::string name(line.substr(0, colon));
      std::ranges::transform(name, name.begin(), [](const unsigned char letter) {
        return static_cast<char>(std::tolower(letter));
      });
      const auto first = line.find_first_not_of(" \t", colon + 1);
      const auto last = line.find_last_not_of(" \t\r\n");
      response.headers[name] = first <= last ? line.substr(first, last - first + 1) : "";
    } else if (transfer.handler != nullptr && response.Succeeded() && !transfer.events) {
      // The empty line after the headers.
      const auto type = response.headers.find("content-type");
      if (type != response.headers.end() &&
          curl_strnequal(type->second.c_str(), kEventStream.data(), kEventStream.size()) != 0) {
        transfer.events.emplace(*transfer.handler, transfer.limit, transfer.last_event);
      }
    }
  } catch (...) {
    transfer.error = std::current_exception();
    return 0;
  }
  return line.size();
}

std::size_t HttpTransport::ReceiveBody(char* bytes, std::size_t size, std::size_t count,
                                       void* data) {
  auto& transfer = *static_cast<Transfer*>(data);
  const std::string_view part(bytes, size * count);
  try {
    if (transfer.events) {
      transfer.ended = !transfer.events->Read(part);
      // The time of the handler is not a silence of the controller.
      transfer.last_byte = std::chrono::steady_clock::now();
      return transfer.ended ? CURL_WRITEFUNC_ERROR : part.size();
    }
    if (part.size() > transfer.limit - transfer.response.body.size()) {
      throw ClientTransportError("The answer of the controller is larger than the limit.");
    }
    transfer.response.body.append(part);
    transfer.last_byte = std::chrono::steady_clock::now();
  } catch (...) {
    transfer.error = std::current_exception();
    return CURL_WRITEFUNC_ERROR;
  }
  return part.size();
}

int HttpTransport::CheckProgress(void* data, std::int64_t, std::int64_t, std::int64_t,
                                 std::int64_t uploaded) {
  auto& transfer = *static_cast<Transfer*>(data);
  // libcurl calls this function also after the end and after an error.
  if (transfer.ended || transfer.error) {
    return 1;
  }
  try {
    if (transfer.stop.stop_requested()) {
      throw ClientTransportError("The program stopped the request. Its result is not known.");
    }
    const auto start = std::chrono::steady_clock::now();
    if (transfer.handler == nullptr) {
      if (uploaded != transfer.uploaded) {
        transfer.last_byte = start;
        transfer.uploaded = uploaded;
      }
      if (transfer.idle_timeout.count() > 0 && start - transfer.last_byte >= transfer.idle_timeout) {
        throw ClientTransportError("The controller transfer timed out.",
                                   Failure(CURLE_OPERATION_TIMEDOUT, transfer.response.status));
      }
      return 0;
    }
    const auto idle = start - transfer.last_byte;
    transfer.ended = !transfer.handler->KeepWaiting();
    // As in ReceiveBody: without the time of the handler.
    transfer.last_byte += std::chrono::steady_clock::now() - start;
    if (Complete(transfer)) {
      transfer.ended = transfer.ended || idle > kCloseTimeout;
    } else if (!transfer.ended && transfer.idle_timeout.count() > 0 &&
               idle > transfer.idle_timeout) {
      throw ClientTransportError("The controller sent nothing during the time limit.");
    }
  } catch (...) {
    transfer.error = std::current_exception();
  }
  return transfer.ended || transfer.error ? 1 : 0;
}

}  // namespace naim::client
