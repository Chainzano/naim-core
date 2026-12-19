#include "naim/api/office/plane_office_stream_request.h"

#include <algorithm>

#include "naim/api/http/route_actions.h"

namespace naim::controller {

std::optional<std::string> PlaneOfficeStreamRequest::PlaneName(const RoutedRequest& request) {
  static const RouteActions<bool> stream{{"office.stream", true}};
  if (stream.Find(request) == nullptr || !IsIdentifier(request.Argument("id"))) {
    return std::nullopt;
  }
  return request.Argument("id");
}

std::optional<std::int64_t> PlaneOfficeStreamRequest::StartAfter(const HttpRequest& request) {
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

bool PlaneOfficeStreamRequest::IsIdentifier(const std::string& value) {
  return !value.empty() && value.size() <= 128 &&
         std::all_of(value.begin(), value.end(), [](unsigned char ch) {
           return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
         });
}

}  // namespace naim::controller
