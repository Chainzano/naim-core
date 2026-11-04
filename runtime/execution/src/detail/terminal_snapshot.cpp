#include "naim/execution/detail/terminal_snapshot.h"
#include "naim/execution/binary_codec.h"
#include "naim/execution/json.h"
#include <array>
#include <map>
#include <stdexcept>

namespace naim::execution::detail {
namespace {
using Bytes = std::vector<std::uint8_t>;
void word(Bytes &bytes, std::uint32_t value) {
  for (const auto shift : {24, 16, 8, 0})
    bytes.push_back(static_cast<std::uint8_t>(value >> shift));
}
std::uint32_t word(const Bytes &bytes, std::size_t &cursor) {
  if (cursor > bytes.size() || bytes.size() - cursor < 4)
    throw std::runtime_error("Incomplete terminal cell record");
  std::uint32_t result = 0;
  for (int index = 0; index < 4; ++index)
    result = (result << 8) | bytes[cursor++];
  return result;
}
bool scalar(std::uint32_t value) {
  return value <= 0x10ffff && !(value >= 0xd800 && value <= 0xdfff);
}
Json frame_json(const TerminalFrame &frame, std::uint64_t offset) {
  if (frame.rows < 1 || frame.rows > 1000 || frame.columns < 1 ||
      frame.columns > 1000 ||
      frame.cells.size() != std::size_t(frame.rows) * frame.columns ||
      frame.cursor_row < 0 || frame.cursor_row >= frame.rows ||
      frame.cursor_column < 0 || frame.cursor_column >= frame.columns)
    throw std::runtime_error("Invalid terminal snapshot dimensions");
  Bytes palette, runs;
  palette.reserve(frame.cells.size() * 7);
  runs.reserve(frame.cells.size() * 14);
  std::map<std::array<std::uint8_t, 7>, std::uint32_t> styles;
  const TerminalCell *previous = nullptr;
  std::uint32_t previous_style = 0, count = 0;
  const auto flush = [&] {
    if (!previous)
      return;
    // Each run uses network byte order: count, palette index, width, scalar
    // count, then Unicode scalars. The two one-byte fields follow the words.
    word(runs, count);
    word(runs, previous_style);
    runs.push_back(static_cast<std::uint8_t>(previous->width));
    runs.push_back(static_cast<std::uint8_t>(previous->text.size()));
    for (const auto point : previous->text)
      word(runs, point);
  };
  for (const auto &cell : frame.cells) {
    if (cell.width < 0 || cell.width > 2 || cell.text.size() > 32)
      throw std::runtime_error("Invalid terminal snapshot cell");
    for (const auto point : cell.text)
      if (!scalar(point))
        throw std::runtime_error("Invalid terminal Unicode scalar");
    const auto flags = static_cast<std::uint8_t>(
        unsigned(cell.bold) | (unsigned(cell.italic) << 1) |
        (unsigned(cell.underline) << 2) | (unsigned(cell.strike) << 3) |
        (unsigned(cell.conceal) << 4));
    const std::array<std::uint8_t, 7> style{cell.foreground.red,
                                            cell.foreground.green,
                                            cell.foreground.blue,
                                            cell.background.red,
                                            cell.background.green,
                                            cell.background.blue,
                                            flags};
    const auto [found, inserted] =
        styles.try_emplace(style, static_cast<std::uint32_t>(styles.size()));
    if (inserted)
      palette.insert(palette.end(), style.begin(), style.end());
    if (previous && previous_style == found->second &&
        previous->width == cell.width && previous->text == cell.text) {
      ++count;
    } else {
      flush();
      previous = &cell;
      previous_style = found->second;
      count = 1;
    }
  }
  flush();
  Json result;
  result["version"] = 2;
  result["rows"] = frame.rows;
  result["columns"] = frame.columns;
  result["cursorRow"] = frame.cursor_row;
  result["cursorColumn"] = frame.cursor_column;
  result["cursorVisible"] = frame.cursor_visible;
  result["alternate"] = frame.alternate_screen;
  result["mouse"] = frame.mouse_tracking;
  result["palette"] = Json::binary(std::move(palette));
  result["runs"] = Json::binary(std::move(runs));
  result["outputOffset"] = offset;
  return result;
}
std::uint64_t number(const Json &json, const char *key, std::uint64_t maximum) {
  const auto &value = json.at(key);
  if (!value.is_number_integer() ||
      (!value.is_number_unsigned() && value.get<std::int64_t>() < 0) ||
      value.get<std::uint64_t>() > maximum)
    throw std::runtime_error(std::string("Invalid terminal snapshot field: ") +
                             key);
  return value.get<std::uint64_t>();
}
OwnedTerminalSnapshot parse_frame(const Json &json,
                                  const ProcessSessionLimits &limits) {
  if (number(json, "version", 2) != 2)
    throw std::runtime_error("Unsupported terminal snapshot format");
  OwnedTerminalSnapshot result;
  auto &frame = result.frame;
  frame.rows = number(json, "rows", 1000);
  frame.columns = number(json, "columns", 1000);
  const auto total = std::size_t(frame.rows) * frame.columns;
  if (!frame.rows || !frame.columns || total > limits.terminal_cells)
    throw std::runtime_error("Terminal snapshot exceeds the cell policy");
  frame.cursor_row = number(json, "cursorRow", frame.rows - 1);
  frame.cursor_column = number(json, "cursorColumn", frame.columns - 1);
  frame.cursor_visible = json.at("cursorVisible").get<bool>();
  frame.alternate_screen = json.at("alternate").get<bool>();
  frame.mouse_tracking = json.at("mouse").get<bool>();
  if (!json.at("palette").is_binary() || !json.at("runs").is_binary())
    throw std::runtime_error("Invalid terminal snapshot cell encoding");
  const auto &palette = json.at("palette").get_binary(),
             &runs = json.at("runs").get_binary();
  if (palette.empty() || palette.size() % 7 || palette.size() / 7 > total ||
      runs.empty() || runs.size() > total * (10 + 32 * 4))
    throw std::runtime_error("Invalid terminal snapshot palette or cell count");
  std::vector<TerminalCell> styles;
  styles.reserve(palette.size() / 7);
  for (std::size_t start = 0; start < palette.size(); start += 7) {
    const auto flags = palette[start + 6];
    if (flags > 31)
      throw std::runtime_error("Invalid terminal snapshot style flags");
    TerminalCell cell;
    cell.foreground = {palette[start], palette[start + 1], palette[start + 2]};
    cell.background = {palette[start + 3], palette[start + 4],
                       palette[start + 5]};
    cell.bold = flags & 1;
    cell.italic = flags & 2;
    cell.underline = flags & 4;
    cell.strike = flags & 8;
    cell.conceal = flags & 16;
    styles.push_back(std::move(cell));
  }
  frame.cells.reserve(total);
  std::size_t cursor = 0;
  while (cursor < runs.size()) {
    const auto count = word(runs, cursor), index = word(runs, cursor);
    if (runs.size() - cursor < 2 || !count ||
        count > total - frame.cells.size() || index >= styles.size())
      throw std::runtime_error("Invalid terminal snapshot cell run");
    auto cell = styles[index];
    cell.width = runs[cursor++];
    const auto points = runs[cursor++];
    if (cell.width > 2 || points > 32)
      throw std::runtime_error(
          "Invalid terminal snapshot cell width or text size");
    for (unsigned point = 0; point < points; ++point) {
      const auto value = word(runs, cursor);
      if (!scalar(value))
        throw std::runtime_error("Invalid terminal snapshot Unicode scalar");
      cell.text += static_cast<char32_t>(value);
    }
    frame.cells.insert(frame.cells.end(), count, cell);
  }
  if (frame.cells.size() != total)
    throw std::runtime_error("Terminal snapshot runs do not fill the screen");
  result.output_offset = number(json, "outputOffset", UINT64_MAX);
  return result;
}
} // namespace
std::string encode_terminal_snapshot(const TerminalFrame &frame,
                                     std::uint64_t offset) {
  const auto document = frame_json(frame, offset);
  std::string bytes;
  bytes.reserve(frame.cells.size() * 32 + 256);
  Json::to_cbor(document, bytes);
  return encode_binary_base64(bytes);
}
OwnedTerminalSnapshot
decode_terminal_snapshot(const std::string &encoded,
                         const ProcessSessionLimits &limits) {
  if (encoded.empty() || encoded.size() > limits.journal_bytes)
    throw std::runtime_error("Invalid terminal snapshot encoding size");
  const auto bytes = decode_binary_base64(encoded, limits.journal_bytes);
  return parse_frame(Json::from_cbor(bytes), limits);
}
} // namespace naim::execution::detail
