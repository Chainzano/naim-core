#include "naim/http/http_request_reader.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace naim::controller {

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

}  // namespace naim::controller
