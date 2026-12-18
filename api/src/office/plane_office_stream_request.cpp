#include "naim/api/office/plane_office_stream_request.h"

#include <algorithm>
#include <string_view>

namespace naim::controller {

namespace {

constexpr std::string_view kPlanesPrefix = "/api/v1/planes/";
constexpr std::string_view kStreamSuffix = "/office/stream";

}  // namespace

std::optional<std::string> PlaneOfficeStreamRequest::PlaneName(const HttpRequest& request) {
  const std::string_view path = request.path;
  if (request.method != "GET" || !path.starts_with(kPlanesPrefix) ||
      !path.ends_with(kStreamSuffix) ||
      path.size() <= kPlanesPrefix.size() + kStreamSuffix.size()) {
    return std::nullopt;
  }
  const auto plane = path.substr(kPlanesPrefix.size(),
                                 path.size() - kPlanesPrefix.size() - kStreamSuffix.size());
  if (!IsIdentifier(std::string(plane))) {
    return std::nullopt;
  }
  return std::string(plane);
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
