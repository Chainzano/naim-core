#include "naim/control/delegation/task_runtime_transport.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <vector>

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include "naim/control/training/training_controller_transport.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr std::size_t kMaxAnswerBytes = 1024 * 1024;
constexpr std::size_t kMaxPartBytes = 45000;
constexpr std::int64_t kHealthTimeoutMs = 100;

// The state of one transfer for the callbacks of libcurl.
struct Transfer {
  std::string body;
  TaskDelegation::Emit emit;
  TaskDelegation::Cancelled cancelled;
  bool stream = false;
  bool failed = false;
};

std::size_t Receive(char* bytes, std::size_t size, std::size_t count, void* data) {
  auto& transfer = *static_cast<Transfer*>(data);
  if (size && count > std::numeric_limits<std::size_t>::max() / size) {
    return 0;
  }
  const auto length = size * count;
  try {
    if (transfer.cancelled && transfer.cancelled()) {
      return 0;
    }
    if (transfer.stream) {
      // Transport chunks are opaque data. They cannot become instructions or
      // executable HTTP headers on the origin Controller.
      const std::vector<unsigned char> chunk(bytes, bytes + length);
      if (length > kMaxPartBytes ||
          !transfer.emit({{"data_base64", naim::EncodeBytesBase64(chunk)}})) {
        transfer.failed = true;
        return 0;
      }
    } else {
      if (length > kMaxAnswerBytes - transfer.body.size()) {
        return 0;
      }
      transfer.body.append(bytes, length);
    }
    return length;
  } catch (...) {
    return 0;
  }
}

int Progress(void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  const auto& transfer = *static_cast<Transfer*>(data);
  try {
    return transfer.cancelled && transfer.cancelled() ? 1 : 0;
  } catch (...) {
    return 1;
  }
}

template <typename Value>
void SetOption(CURL* client, CURLoption option, Value value) {
  if (curl_easy_setopt(client, option, value) != CURLE_OK) {
    throw TaskDelegationError("transport_unavailable", "Cannot configure the task transport.");
  }
}

}  // namespace

HttpResponse TaskRuntimeTransport::Post(const Request& request, const TaskDelegation::Emit& emit,
                                        const TaskDelegation::Cancelled& cancelled) {
  return Send("POST", request, emit, cancelled);
}

bool TaskRuntimeTransport::IsReady(const std::string& endpoint) {
  Request request;
  request.url = endpoint + "/health";
  request.content_type = "application/json";
  request.timeout_ms = kHealthTimeoutMs;
  const auto health = Send("GET", request, {}, {});
  const auto state = json::parse(health.body, nullptr, false);
  return health.status_code == 200 && (!state.is_object() || state.value("ready", true));
}

HttpResponse TaskRuntimeTransport::Send(const std::string& method, const Request& request,
                                        const TaskDelegation::Emit& emit,
                                        const TaskDelegation::Cancelled& cancelled) {
  // Reuse NAIM's URL normalization and libcurl initialization.
  (void)TrainingControllerEndpoint(request.url);
  const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> client(curl_easy_init(),
                                                                   curl_easy_cleanup);
  const auto content_header = "Content-Type: " + request.content_type;
  const std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
      curl_slist_append(nullptr, content_header.c_str()), curl_slist_free_all);
  if (!client || !headers) {
    throw TaskDelegationError("transport_unavailable", "The task transport is unavailable.");
  }
  Transfer transfer{{}, emit, cancelled, request.stream, false};
  SetOption(client.get(), CURLOPT_URL, request.url.c_str());
  SetOption(client.get(), CURLOPT_CUSTOMREQUEST, method.c_str());
  SetOption(client.get(), CURLOPT_POSTFIELDS, request.body.c_str());
  SetOption(client.get(), CURLOPT_POSTFIELDSIZE_LARGE,
            static_cast<curl_off_t>(request.body.size()));
  SetOption(client.get(), CURLOPT_HTTPHEADER, headers.get());
  SetOption(client.get(), CURLOPT_CONNECTTIMEOUT_MS, std::min<long>(2000, request.timeout_ms));
  SetOption(client.get(), CURLOPT_TIMEOUT_MS, static_cast<long>(request.timeout_ms));
  SetOption(client.get(), CURLOPT_NOSIGNAL, 1L);
  SetOption(client.get(), CURLOPT_FOLLOWLOCATION, 0L);
  SetOption(client.get(), CURLOPT_PROXY, "");
  SetOption(client.get(), CURLOPT_PROTOCOLS_STR, "http,https");
  SetOption(client.get(), CURLOPT_SSL_VERIFYPEER, 1L);
  SetOption(client.get(), CURLOPT_SSL_VERIFYHOST, 2L);
  SetOption(client.get(), CURLOPT_WRITEFUNCTION, Receive);
  SetOption(client.get(), CURLOPT_WRITEDATA, &transfer);
  SetOption(client.get(), CURLOPT_NOPROGRESS, 0L);
  SetOption(client.get(), CURLOPT_XFERINFOFUNCTION, Progress);
  SetOption(client.get(), CURLOPT_XFERINFODATA, &transfer);
  const auto code = curl_easy_perform(client.get());
  long status = 0;
  curl_easy_getinfo(client.get(), CURLINFO_RESPONSE_CODE, &status);
  char* answer_type = nullptr;
  curl_easy_getinfo(client.get(), CURLINFO_CONTENT_TYPE, &answer_type);
  if (code != CURLE_OK) {
    throw TaskDelegationError(transfer.failed ? "stream_backpressure" : "transport_failed",
                              "The task transport did not complete.");
  }
  return {static_cast<int>(status),
          answer_type ? answer_type : "application/octet-stream",
          transfer.body,
          {}};
}

}  // namespace naim::controller
