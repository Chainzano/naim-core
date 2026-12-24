#include "naim/http/public_address.h"

#include <string_view>
#include <utility>

#include "naim/http/http_request_reader.h"

namespace naim::controller {

PublicAddress::PublicAddress(SignInSettings settings)
    : settings_(std::move(settings)), cookie_path_(CookiePath(settings_.base_path)) {}

std::string PublicAddress::CookiePath(const std::string& base_path) {
  const auto path = HttpRequestReader::Trim(base_path);
  const auto last = path.find_last_not_of('/');
  if (last == std::string::npos) {
    return "/";
  }
  return (path.front() == '/' ? "" : "/") + path.substr(0, last + 1);
}

std::string PublicAddress::WebAuthnRpId(const HttpRequest& request) const {
  return settings_.rp_id.empty() ? HostWithoutPort(HostHeader(request)) : settings_.rp_id;
}

std::string PublicAddress::WebAuthnOrigin(const HttpRequest& request) const {
  return settings_.origin.empty() ? Scheme(request) + "://" + HostHeader(request)
                                  : settings_.origin;
}

std::string PublicAddress::SessionCookieHeader(const std::string& token,
                                               const HttpRequest& request) const {
  return "naim.sid=" + token + "; Path=" + cookie_path_ + "; HttpOnly; SameSite=Strict" +
         (Scheme(request) == "https" ? "; Secure" : "");
}

std::string PublicAddress::ClearSessionCookieHeader(const HttpRequest& request) const {
  return "naim.sid=; Path=" + cookie_path_ +
         "; HttpOnly; SameSite=Strict; Expires=Thu, 01 Jan 1970 00:00:00 GMT" +
         (Scheme(request) == "https" ? "; Secure" : "");
}

bool PublicAddress::IsSecureTransport(const HttpRequest& request) const {
  return Scheme(request) == "https" ||
         IsLoopbackAddress(request.remote_address);
}

std::string PublicAddress::RemoteAddress(const HttpRequest& request) const {
  if (IsTrustedProxyAddress(request.remote_address)) {
    if (const auto forwarded = HttpRequestReader::Header(request, "x-forwarded-for");
        forwarded.has_value()) {
      // A proxy adds its entry at the end. A client can send the entries before it.
      return HttpRequestReader::Trim(forwarded->substr(forwarded->rfind(',') + 1));
    }
    if (const auto real_ip = HttpRequestReader::Header(request, "x-real-ip");
        real_ip.has_value()) {
      return HttpRequestReader::Trim(*real_ip);
    }
  }
  return request.remote_address;
}

bool PublicAddress::IsLoopbackAddress(const std::string& address) {
  return address == "127.0.0.1" || address == "::1";
}

bool PublicAddress::IsDirectLoopbackRequest(const HttpRequest& request) {
  if (!IsLoopbackAddress(request.remote_address)) {
    return false;
  }
  for (const auto& [name, value] : request.headers) {
    const auto key = HttpRequestReader::Lowercase(name);
    if (key == "forwarded" || key == "via" || key == "x-real-ip" || key.starts_with("x-forwarded-")) {
      return false;
    }
  }
  const auto host = HttpRequestReader::Header(request, "host");
  if (!host) {
    return false;
  }
  const auto authority = HttpRequestReader::Lowercase(HttpRequestReader::Trim(*host));
  for (const std::string_view local : {"localhost", "127.0.0.1", "[::1]"}) {
    if (authority == local) {
      return true;
    }
    if (authority.starts_with(local) && authority.size() > local.size() + 1 &&
        authority[local.size()] == ':' &&
        authority.find_first_not_of("0123456789", local.size() + 1) == std::string::npos) {
      return true;
    }
  }
  return false;
}

bool PublicAddress::IsTrustedProxyAddress(const std::string& address) const {
  if (!settings_.trust_proxy_headers) {
    return false;
  }
  if (IsLoopbackAddress(address) || address.rfind("10.", 0) == 0 ||
      address.rfind("192.168.", 0) == 0) {
    return true;
  }
  if (address.rfind("172.", 0) != 0) {
    return false;
  }
  const auto second_dot = address.find('.', 4);
  if (second_dot == std::string::npos) {
    return false;
  }
  try {
    const int second_octet = std::stoi(address.substr(4, second_dot - 4));
    return second_octet >= 16 && second_octet <= 31;
  } catch (...) {
    return false;
  }
}

std::optional<std::string> PublicAddress::OwnHostName(const HttpRequest& request) const {
  const auto host =
      HttpRequestReader::Lowercase(HostWithoutPort(HttpRequestReader::Trim(HostHeader(request))));
  if (host == "localhost" || IsLoopbackAddress(host)) {
    // Another computer, or a caller behind a proxy, can also send this name.
    const bool local = IsLoopbackAddress(request.remote_address) &&
                       !HttpRequestReader::Header(request, "x-forwarded-for") &&
                       !HttpRequestReader::Header(request, "x-real-ip") &&
                       !HttpRequestReader::Header(request, "x-forwarded-host");
    return local ? std::optional(host) : std::nullopt;
  }
  const auto& origin = settings_.origin;
  const auto scheme = origin.find("://");
  if (scheme == std::string::npos ||
      HttpRequestReader::Lowercase(HostWithoutPort(origin.substr(scheme + 3))) != host) {
    return std::nullopt;
  }
  return host;
}

std::string PublicAddress::HostHeader(const HttpRequest& request) const {
  if (IsTrustedProxyAddress(request.remote_address)) {
    if (const auto forwarded = HttpRequestReader::Header(request, "x-forwarded-host");
        forwarded.has_value()) {
      return *forwarded;
    }
  }
  if (const auto host = HttpRequestReader::Header(request, "host"); host.has_value()) {
    return *host;
  }
  return "127.0.0.1:18081";
}

std::string PublicAddress::Scheme(const HttpRequest& request) const {
  if (!IsTrustedProxyAddress(request.remote_address)) {
    return "http";
  }
  if (const auto forwarded = HttpRequestReader::Header(request, "x-forwarded-proto");
      forwarded.has_value()) {
    const auto first = HttpRequestReader::Trim(forwarded->substr(0, forwarded->find(',')));
    if (!first.empty()) {
      return HttpRequestReader::Lowercase(first);
    }
  }
  if (const auto forwarded = HttpRequestReader::Header(request, "forwarded");
      forwarded.has_value()) {
    const std::string lowered = HttpRequestReader::Lowercase(*forwarded);
    const auto proto_pos = lowered.find("proto=");
    if (proto_pos != std::string::npos) {
      const auto value_begin = proto_pos + 6;
      const auto value_end = lowered.find_first_of(";,\t ", value_begin);
      const auto value =
          HttpRequestReader::Trim(lowered.substr(value_begin, value_end - value_begin));
      if (!value.empty()) {
        return value;
      }
    }
  }
  if (const auto forwarded = HttpRequestReader::Header(request, "x-forwarded-ssl");
      forwarded.has_value()) {
    if (HttpRequestReader::Lowercase(HttpRequestReader::Trim(*forwarded)) == "on") {
      return "https";
    }
  }
  if (const auto forwarded = HttpRequestReader::Header(request, "x-forwarded-port");
      forwarded.has_value()) {
    if (HttpRequestReader::Trim(*forwarded) == "443") {
      return "https";
    }
  }
  return "http";
}

std::string PublicAddress::HostWithoutPort(const std::string& host_header) {
  if (host_header.empty()) {
    return host_header;
  }
  if (host_header.front() == '[') {
    const auto close = host_header.find(']');
    return close == std::string::npos ? host_header
                                      : host_header.substr(1, close - 1);
  }
  const auto colon = host_header.find(':');
  return colon == std::string::npos ? host_header
                                    : host_header.substr(0, colon);
}

}  // namespace naim::controller
