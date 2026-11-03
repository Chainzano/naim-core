#include "naim/execution/binary_codec.h"
#include "naim/execution/detail/terminal_snapshot.h"
#include <iostream>
#include <stdexcept>

using namespace naim::execution;
namespace {
int checks = 0;
void expect(bool value, const char *message) {
  ++checks;
  if (!value)
    throw std::runtime_error(message);
}
std::string encode(const Json &value) {
  std::string bytes;
  Json::to_cbor(value, bytes);
  return encode_binary_base64(bytes);
}
} // namespace
int main() {
  TerminalScreen screen(2, 4);
  screen.Feed("\033[?1049h\033[1;3;4;8;9;38;2;120;190;255mA\033[0m界");
  const auto source = screen.Frame();
  const auto encoded = detail::encode_terminal_snapshot(source, UINT64_MAX - 1);
  const auto decoded = detail::decode_terminal_snapshot(encoded, {});
  expect(decoded.output_offset == UINT64_MAX - 1 &&
             decoded.frame.alternate_screen,
         "Snapshot lost its full cursor or alternate-screen state");
  expect(decoded.frame.cells.size() == 8 &&
             decoded.frame.cells[1].text == U"界" &&
             decoded.frame.cells[1].width == 2 &&
             decoded.frame.cells[2].width == 0,
         "Snapshot lost wide Unicode cells");
  const auto &style = decoded.frame.cells[0];
  expect(style.text == U"A" && style.bold && style.italic && style.underline &&
             style.strike && style.conceal && style.foreground.red == 120 &&
             style.foreground.green == 190 && style.foreground.blue == 255,
         "Snapshot lost Unicode, color or style attributes");
  const auto document = Json::from_cbor(decode_binary_base64(encoded));
  const auto rejects = [&](auto mutate) {
    auto damaged = document;
    mutate(damaged);
    bool rejected = false;
    try {
      detail::decode_terminal_snapshot(encode(damaged), {});
    } catch (const std::exception &) {
      rejected = true;
    }
    expect(rejected, "Malformed snapshot was accepted");
  };
  rejects([](Json &value) { value["version"] = 1; });
  rejects([](Json &value) { value["rows"] = -1; });
  rejects([](Json &value) { value["cursorRow"] = 2; });
  rejects([](Json &value) { value["outputOffset"] = -1; });
  rejects([](Json &value) { value["palette"] = Json::array({0, 0, 0}); });
  rejects([](Json &value) { value["palette"].get_binary()[6] = 0x80; });
  rejects([](Json &value) { value["runs"].get_binary().pop_back(); });
  rejects([](Json &value) {
    auto &runs = value["runs"].get_binary();
    for (unsigned i = 0; i < 4; ++i)
      runs[i] = 0;
  });
  rejects([](Json &value) { value["runs"].get_binary()[3] = 9; });
  rejects([](Json &value) {
    auto &runs = value["runs"].get_binary();
    for (unsigned i = 4; i < 8; ++i)
      runs[i] = 255;
  });
  rejects([](Json &value) { value["runs"].get_binary()[8] = 3; });
  rejects([](Json &value) { value["runs"].get_binary()[9] = 33; });
  rejects([](Json &value) {
    auto &runs = value["runs"].get_binary();
    runs[10] = 0;
    runs[11] = 0;
    runs[12] = 0xd8;
    runs[13] = 0;
  });
  ProcessSessionLimits limits;
  limits.terminal_cells = 7;
  bool rejected = false;
  try {
    detail::decode_terminal_snapshot(encoded, limits);
  } catch (const std::exception &) {
    rejected = true;
  }
  expect(rejected, "Snapshot bypassed the configured cell budget");
  std::cout << "Terminal snapshot: " << checks << " checks PASS\n";
}
