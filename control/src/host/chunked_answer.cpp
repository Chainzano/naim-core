#include "naim/control/host/chunked_answer.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <stdexcept>

namespace naim::controller {

namespace {

std::string Lowercase(std::string value) {
  std::ranges::transform(value, value.begin(),
                         [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return value;
}

auto FindHeader(HttpResponse& answer, const std::string& name) {
  return std::ranges::find_if(answer.headers,
                              [&](const auto& item) { return Lowercase(item.first) == name; });
}

void EraseHeader(HttpResponse& answer, const std::string& name) {
  const auto header = FindHeader(answer, name);
  if (header != answer.headers.end()) {
    answer.headers.erase(header);
  }
}

}  // namespace

void ChunkedAnswer::Decode(HttpResponse& answer) {
  const auto encoding = FindHeader(answer, "transfer-encoding");
  if (encoding == answer.headers.end() || !Lowercase(encoding->second).contains("chunked")) {
    return;
  }
  answer.body = Content(answer.body);
  EraseHeader(answer, "transfer-encoding");
  EraseHeader(answer, "content-length");
}

std::string ChunkedAnswer::Content(const std::string& encoded) {
  std::string decoded;
  std::size_t offset = 0;
  while (true) {
    const std::size_t line_end = encoded.find("\r\n", offset);
    if (line_end == std::string::npos) {
      throw std::runtime_error("incomplete HTTP chunk size");
    }
    const auto chunk_size = ChunkSize(encoded.substr(offset, line_end - offset));
    const std::size_t chunk_begin = line_end + 2;
    if (chunk_size == 0) {
      if (encoded.size() < chunk_begin + 2) {
        throw std::runtime_error("incomplete final HTTP chunk");
      }
      return decoded;
    }
    if (encoded.size() < chunk_begin + chunk_size + 2) {
      throw std::runtime_error("incomplete HTTP chunk body");
    }
    if (encoded.compare(chunk_begin + chunk_size, 2, "\r\n") != 0) {
      throw std::runtime_error("invalid HTTP chunk terminator");
    }
    decoded.append(encoded, chunk_begin, chunk_size);
    offset = chunk_begin + chunk_size + 2;
  }
}

std::size_t ChunkedAnswer::ChunkSize(std::string text) {
  text = text.substr(0, text.find(';'));
  const auto is_space = [](unsigned char ch) { return std::isspace(ch) != 0; };
  text.erase(text.begin(), std::ranges::find_if_not(text, is_space));
  while (!text.empty() && is_space(text.back())) {
    text.pop_back();
  }
  if (text.empty()) {
    throw std::runtime_error("empty HTTP chunk size");
  }
  try {
    std::size_t parsed = 0;
    const unsigned long long value = std::stoull(text, &parsed, 16);
    if (parsed == text.size() && value <= std::numeric_limits<std::size_t>::max()) {
      return static_cast<std::size_t>(value);
    }
  } catch (const std::exception&) {
  }
  throw std::runtime_error("invalid HTTP chunk size '" + text + "'");
}

}  // namespace naim::controller
