#include "naim/execution/process_client.h"
#include "naim/execution/detail/terminal_snapshot.h"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace naim::execution {
namespace {
Json invoke(const ProcessExchange &exchange, const std::string &operation,
            const Json &request) {
  auto response = exchange(operation, request);
  if (!response.is_object() || response.value("status", std::string{}) != "ok")
    throw std::runtime_error(
        response.is_object()
            ? response.value(
                  "message",
                  std::string("The process owner returned no result"))
            : "The process owner returned an invalid result");
  return response;
}
std::uint64_t number(const Json &value, std::uint64_t maximum) {
  if (!value.is_number_integer() ||
      (!value.is_number_unsigned() && value.get<std::int64_t>() < 0) ||
      value.get<std::uint64_t>() > maximum)
    throw std::runtime_error(
        "The terminal owner returned an invalid size or offset");
  return value.get<std::uint64_t>();
}
void identifier(const std::string &value) {
  if (value.size() < 16 || value.size() > 128 ||
      value.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") !=
          std::string::npos)
    throw std::invalid_argument(
        "The terminal request requires an exact session and capture ID");
}
} // namespace
Json request_terminal_snapshot(const ProcessExchange &exchange,
                               const std::string &session_id,
                               const std::string &capture_id,
                               std::size_t maximum_bytes,
                               std::size_t history_offset) {
  if (!exchange || !maximum_bytes || maximum_bytes > 64ULL * 1024 * 1024 ||
      history_offset > kTerminalHistoryLines)
    throw std::invalid_argument(
        "The terminal request needs an owner and bounded storage");
  identifier(session_id);
  identifier(capture_id);
  const Json capture{{"sessionId", session_id}, {"captureId", capture_id}};
  const auto release = [&] {
    invoke(exchange, "process_terminal_release", capture);
  };
  Json response;
  try {
    auto viewport = capture;
    viewport["historyOffset"] = history_offset;
    response = invoke(exchange, "process_terminal_capture", viewport);
    const auto descriptor = response.at("snapshot");
    const auto size = number(descriptor.at("encodedBytes"), maximum_bytes);
    const auto chunk = number(descriptor.at("partBytes"), 256 * 1024);
    const auto offset = number(descriptor.at("outputOffset"),
                               std::numeric_limits<std::uint64_t>::max());
    const auto id = descriptor.at("snapshotId").get<std::string>();
    const auto history_size =
        number(descriptor.at("historySize"), kTerminalHistoryLines);
    if (number(descriptor.at("historyOffset"), history_size) !=
        std::min<std::size_t>(history_offset, history_size))
      throw std::runtime_error(
          "The terminal snapshot belongs to another viewport");
    identifier(id);
    if (!chunk || !size || descriptor.at("sessionId") != session_id ||
        descriptor.at("captureId") != capture_id ||
        !descriptor.at("current").is_boolean() ||
        !descriptor.at("inputOpen").is_boolean() ||
        descriptor.at("format") != "maglev-terminal-cbor-base64-v2")
      throw std::runtime_error(
          "The terminal snapshot names another source or format");
    std::string encoded;
    encoded.reserve(size);
    while (encoded.size() < size) {
      const auto count = std::min<std::uint64_t>(chunk, size - encoded.size());
      const auto part = invoke(exchange, "process_terminal_part",
                               {{"sessionId", session_id},
                                {"snapshotId", id},
                                {"offset", encoded.size()},
                                {"count", count}});
      if (part.at("snapshot") != descriptor ||
          number(part.at("offset"), size) != encoded.size())
        throw std::runtime_error(
            "The terminal part names another snapshot or cursor");
      const auto &bytes = part.at("encodedPart").get_ref<const std::string &>();
      if (bytes.size() != count)
        throw std::runtime_error(
            "The terminal owner returned an incomplete part");
      encoded += bytes;
    }
    const auto decoded = detail::decode_terminal_snapshot(encoded, {});
    if (decoded.output_offset != offset)
      throw std::runtime_error(
          "The terminal frame cursor differs from its descriptor");
    const auto selected_history =
        number(descriptor.at("historyOffset"), history_size);
    if ((selected_history &&
         (decoded.frame.cursor_visible || decoded.frame.mouse_tracking)) ||
        (decoded.frame.alternate_screen && (history_size || selected_history)))
      throw std::runtime_error(
          "The terminal history metadata differs from its frame");
    response["encodedFrame"] = std::move(encoded);
  } catch (...) {
    // The known capture ID can release a capture even after its creation
    // acknowledgement is lost. Cleanup never repeats process execution.
    try {
      release();
    } catch (...) {
    }
    throw;
  }
  try {
    release();
  } catch (const std::exception &error) {
    // Lost cleanup cannot invalidate the verified frame. The caller retains
    // the capture ID and can perform explicit cleanup after reconnect.
    response["snapshotCleanupError"] = error.what();
  }
  return response;
}
} // namespace naim::execution
