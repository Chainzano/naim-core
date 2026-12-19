#include "naim/http/http_request_reader.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>

namespace naim::controller {

std::string HttpRequestReader::WebAuthnRpId(const HttpRequest& request) {
  if (const auto env = HttpRequestReader::EnvString("NAIM_WEBAUTHN_RP_ID"); env.has_value()) {
    return *env;
  }
  return HostWithoutPort(HostHeader(request));
}

std::string HttpRequestReader::WebAuthnOrigin(const HttpRequest& request) {
  if (const auto env = HttpRequestReader::EnvString("NAIM_WEBAUTHN_ORIGIN"); env.has_value()) {
    return *env;
  }
  return Scheme(request) + "://" + HostHeader(request);
}

std::string HttpRequestReader::SessionCookieHeader(const std::string& token,
                                                   const HttpRequest& request,
                                                   const std::string& public_base_path) {
  std::string value =
      "naim.sid=" + token + "; Path=" +
      (public_base_path.empty() ? "/" : public_base_path) +
      "; HttpOnly; SameSite=Strict";
  if (Scheme(request) == "https") {
    value += "; Secure";
  }
  return value;
}

std::string HttpRequestReader::ClearSessionCookieHeader(const HttpRequest& request,
                                                        const std::string& public_base_path) {
  std::string value =
      "naim.sid=; Path=" +
      (public_base_path.empty() ? "/" : public_base_path) +
      "; HttpOnly; SameSite=Strict; Expires=Thu, 01 Jan 1970 00:00:00 GMT";
  if (Scheme(request) == "https") {
    value += "; Secure";
  }
  return value;
}

bool HttpRequestReader::IsSecureTransport(const HttpRequest& request) {
  return Scheme(request) == "https" ||
         IsLoopbackAddress(request.remote_address);
}

std::string HttpRequestReader::RemoteAddress(const HttpRequest& request) {
  if (IsTrustedProxyAddress(request.remote_address)) {
    if (const auto forwarded = Header(request, "x-forwarded-for");
        forwarded.has_value()) {
      return Trim(forwarded->substr(0, forwarded->find(',')));
    }
    if (const auto real_ip = Header(request, "x-real-ip");
        real_ip.has_value()) {
      return Trim(*real_ip);
    }
  }
  return request.remote_address;
}

std::optional<std::string> HttpRequestReader::Header(const HttpRequest& request,
                                                     const std::string& key) {
  const auto it = request.headers.find(Lowercase(key));
  if (it == request.headers.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<std::string> HttpRequestReader::Cookie(const HttpRequest& request,
                                                     const std::string& name) {
  const auto cookie_header = Header(request, "cookie");
  if (!cookie_header.has_value()) {
    return std::nullopt;
  }
  std::istringstream stream(*cookie_header);
  std::string item;
  while (std::getline(stream, item, ';')) {
    const auto eq = item.find('=');
    if (eq == std::string::npos) {
      continue;
    }
    const std::string cookie_name = Trim(item.substr(0, eq));
    if (cookie_name != name) {
      continue;
    }
    return Trim(item.substr(eq + 1));
  }
  return std::nullopt;
}

std::optional<std::string> HttpRequestReader::BearerToken(const HttpRequest& request) {
  const auto authorization = Header(request, "authorization");
  if (!authorization.has_value()) {
    return std::nullopt;
  }
  const std::string lowered = Lowercase(*authorization);
  if (lowered.rfind("bearer ", 0) != 0) {
    return std::nullopt;
  }
  return Trim(authorization->substr(7));
}

bool HttpRequestReader::IsLoopbackAddress(const std::string& address) {
  return address == "127.0.0.1" || address == "::1";
}

bool HttpRequestReader::IsTrustedProxyAddress(const std::string& address) {
  const char* trust_proxy_headers = std::getenv("NAIM_TRUST_PROXY_HEADERS");
  if (trust_proxy_headers == nullptr ||
      (std::string(trust_proxy_headers) != "1" &&
       Lowercase(trust_proxy_headers) != "true")) {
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

std::optional<std::string> HttpRequestReader::OwnHostName(const HttpRequest& request) {
  const auto host = Lowercase(HostWithoutPort(Trim(HostHeader(request))));
  if (host == "localhost" || IsLoopbackAddress(host)) {
    // Another computer, or a caller behind a proxy, can also send this name.
    const bool local = IsLoopbackAddress(request.remote_address) &&
                       !Header(request, "x-forwarded-for") && !Header(request, "x-real-ip") &&
                       !Header(request, "x-forwarded-host");
    return local ? std::optional(host) : std::nullopt;
  }
  const auto origin = EnvString("NAIM_WEBAUTHN_ORIGIN").value_or("");
  const auto scheme = origin.find("://");
  if (scheme == std::string::npos ||
      Lowercase(HostWithoutPort(origin.substr(scheme + 3))) != host) {
    return std::nullopt;
  }
  return host;
}

std::string HttpRequestReader::HostHeader(const HttpRequest& request) {
  if (IsTrustedProxyAddress(request.remote_address)) {
    if (const auto forwarded = Header(request, "x-forwarded-host");
        forwarded.has_value()) {
      return *forwarded;
    }
  }
  if (const auto host = Header(request, "host"); host.has_value()) {
    return *host;
  }
  return "127.0.0.1:18081";
}

std::string HttpRequestReader::Scheme(const HttpRequest& request) {
  if (!IsTrustedProxyAddress(request.remote_address)) {
    return "http";
  }
  if (const auto forwarded = Header(request, "x-forwarded-proto");
      forwarded.has_value()) {
    const auto first = Trim(forwarded->substr(0, forwarded->find(',')));
    if (!first.empty()) {
      return Lowercase(first);
    }
  }
  if (const auto forwarded = Header(request, "forwarded");
      forwarded.has_value()) {
    const std::string lowered = Lowercase(*forwarded);
    const auto proto_pos = lowered.find("proto=");
    if (proto_pos != std::string::npos) {
      const auto value_begin = proto_pos + 6;
      const auto value_end = lowered.find_first_of(";,\t ", value_begin);
      const auto value =
          Trim(lowered.substr(value_begin, value_end - value_begin));
      if (!value.empty()) {
        return value;
      }
    }
  }
  if (const auto forwarded = Header(request, "x-forwarded-ssl");
      forwarded.has_value()) {
    if (Lowercase(Trim(*forwarded)) == "on") {
      return "https";
    }
  }
  if (const auto forwarded = Header(request, "x-forwarded-port");
      forwarded.has_value()) {
    if (Trim(*forwarded) == "443") {
      return "https";
    }
  }
  return "http";
}

std::string HttpRequestReader::HostWithoutPort(const std::string& host_header) {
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

std::string HttpRequestReader::Trim(const std::string& value) {
  const auto begin = value.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) {
    return "";
  }
  const auto end = value.find_last_not_of(" \t\r\n");
  return value.substr(begin, end - begin + 1);
}

std::string HttpRequestReader::Lowercase(std::string value) {
  std::transform(
      value.begin(), value.end(), value.begin(),
      [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return value;
}

std::optional<std::string> HttpRequestReader::EnvString(const char* key) {
  if (const char* value = std::getenv(key); value != nullptr && value[0] != '\0') {
    return std::string(value);
  }
  return std::nullopt;
}

}  // namespace naim::controller
