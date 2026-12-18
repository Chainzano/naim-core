#include "naim/control/office/plane_office_stream.h"

#include <algorithm>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/http/controller_network_manager.h"
#include "naim/control/office/plane_office_service.h"
#include "naim/control/office/plane_office_transport.h"
#include "naim/control/office/socket_office_stream_sink.h"

namespace naim::controller {

namespace {

using nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr std::string_view kPlanesPrefix = "/api/v1/planes/";
constexpr std::string_view kStreamSuffix = "/office/stream";

bool Succeeded(const HttpResponse& response) {
  return response.status_code >= 200 && response.status_code < 300;
}

bool Identifier(std::string_view value) {
  return !value.empty() && value.size() <= 128 &&
         std::all_of(value.begin(), value.end(), [](unsigned char ch) {
           return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
         });
}

// The SSE event name of an office event kind: only a-z, 0-9 and "_".
std::string EventName(const std::string& kind) {
  std::string name = "office.";
  for (const char ch : kind) {
    if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_') {
      name.push_back(ch);
    }
  }
  return name == "office." ? "office.event" : name;
}

void SendError(OfficeStreamSink& sink, std::int64_t after, const HttpResponse& response,
               const std::string& fallback) {
  auto code = PlaneOfficeService::ErrorCode(response);
  sink.Event(after, "office.error",
             json{{"status", response.status_code},
                  {"error", code.empty() ? fallback : code}}
                 .dump());
}

}  // namespace

std::optional<std::string> PlaneOfficeStream::PlaneName(const HttpRequest& request) {
  const std::string_view path = request.path;
  if (request.method != "GET" || !path.starts_with(kPlanesPrefix) ||
      !path.ends_with(kStreamSuffix) ||
      path.size() <= kPlanesPrefix.size() + kStreamSuffix.size()) {
    return std::nullopt;
  }
  const auto plane = path.substr(kPlanesPrefix.size(),
                                 path.size() - kPlanesPrefix.size() - kStreamSuffix.size());
  if (!Identifier(plane)) {
    return std::nullopt;
  }
  return std::string(plane);
}

std::optional<std::int64_t> PlaneOfficeStream::StartAfter(const HttpRequest& request) {
  std::string value;
  if (const auto after = request.query_params.find("after");
      after != request.query_params.end()) {
    value = after->second;
  } else if (const auto header = request.headers.find("last-event-id");
             header != request.headers.end()) {
    value = header->second;
  } else {
    return 0;
  }
  if (value.empty() || value.size() > 18 ||
      !std::all_of(value.begin(), value.end(),
                   [](unsigned char ch) { return ch >= '0' && ch <= '9'; })) {
    return std::nullopt;
  }
  return std::stoll(value);
}

void PlaneOfficeStream::Run(OfficeTransport& transport,
                            OfficeStreamSink& sink,
                            std::int64_t after) const {
  auto last_frame = Clock::now();
  bool state_due = true;
  for (;;) {
    if (state_due) {
      const auto state = transport.Send("GET", "", {}, "");
      if (!Succeeded(state)) {
        SendError(sink, after, state, "office_unavailable");
        return;
      }
      const auto body = json::parse(state.body, nullptr, false);
      if (!sink.Event(after, "office.state", body.is_discarded() ? "{}" : body.dump())) {
        return;
      }
      state_due = false;
      last_frame = Clock::now();
    }
    const auto started = Clock::now();
    const auto response = transport.Send("GET", "/events",
                                         {{"after", std::to_string(after)},
                                          {"limit", std::to_string(kBatchLimit)},
                                          {"wait_ms", std::to_string(kWaitMs)}},
                                         "");
    const auto body = json::parse(response.body, nullptr, false);
    if (!Succeeded(response) || !body.is_object() || !body.contains("events") ||
        !body.at("events").is_array()) {
      SendError(sink, after, response, "office_events_invalid");
      return;
    }
    // The office removed events after `after`: the client reads the state
    // again (it follows this event) and does not count on the lost events.
    if (body.value("gap", false)) {
      const nlohmann::json gap{{"after", after}, {"oldest_seq", body.value("oldest_seq", 0LL)}};
      if (!sink.Event(after, "office.gap", gap.dump())) {
        return;
      }
      state_due = true;
    }
    const auto& events = body.at("events");
    for (const auto& event : events) {
      if (!event.is_object() || !event.contains("seq") ||
          !event.at("seq").is_number_integer()) {
        continue;
      }
      const auto seq = event.at("seq").get<std::int64_t>();
      if (seq <= after) {
        continue;
      }
      const auto kind = event.contains("kind") && event.at("kind").is_string()
                            ? event.at("kind").get<std::string>()
                            : std::string();
      if (!sink.Event(seq, EventName(kind), event.dump())) {
        return;
      }
      after = seq;
      state_due = true;
      last_frame = Clock::now();
    }
    if (Clock::now() - last_frame >= kKeepAlive) {
      if (!sink.Comment(" keepalive")) {
        return;
      }
      last_frame = Clock::now();
    }
    // Through the hostd proxy the office answers at once: wait before the
    // next request. A full group of events continues at once.
    const bool full = events.size() >= static_cast<std::size_t>(kBatchLimit);
    const auto pause = !full && Clock::now() - started < kPollInterval
                           ? std::chrono::duration_cast<std::chrono::milliseconds>(kPollInterval)
                           : std::chrono::milliseconds(0);
    if (!sink.Wait(pause)) {
      return;
    }
  }
}

void PlaneOfficeStream::Serve(naim::platform::SocketHandle client_fd,
                              const std::string& db_path,
                              const std::string& plane_name,
                              std::int64_t after) const {
  SocketOfficeStreamSink sink(client_fd);
  if (sink.Start()) {
    PlaneOfficeTransport transport(db_path, plane_name);
    Run(transport, sink, after);
  }
  ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
}

}  // namespace naim::controller
