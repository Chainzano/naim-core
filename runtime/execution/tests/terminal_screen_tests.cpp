#include "naim/execution/terminal_screen.h"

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
std::u32string row(const TerminalFrame &frame, int index) {
  std::u32string text;
  for (int column = 0; column < frame.columns; ++column) {
    const auto &cell = frame.cells.at(index * frame.columns + column);
    if (cell.text.empty())
      text += U' ';
    else
      text += cell.text;
  }
  while (!text.empty() && text.back() == U' ')
    text.pop_back();
  return text;
}
} // namespace
int main() {
  TerminalScreen terminal(5, 40);
  terminal.Feed("hello\r\nworld");
  auto frame = terminal.Frame();
  expect(row(frame, 0) == U"hello" && row(frame, 1) == U"world",
         "terminal line movement differs");
  terminal.Feed("\rNEW\033[K");
  expect(row(terminal.Frame(), 1) == U"NEW",
         "erase line did not replace old text");
  terminal.Feed("\033[3;4H\033[1;3;4;38;2;120;190;255mX\033[0m");
  frame = terminal.Frame();
  const auto cell = frame.cells.at(2 * 40 + 3);
  expect(cell.text == U"X" && cell.bold && cell.italic && cell.underline &&
             cell.foreground.red == 120 && cell.foreground.green == 190 &&
             cell.foreground.blue == 255,
         "SGR attributes, RGB color or absolute positioning differ");
  terminal.Feed("\033[?1049h\033[2J\033[Hfullscreen");
  expect(terminal.Frame().alternate_screen &&
             row(terminal.Frame(), 0) == U"fullscreen",
         "alternate screen did not open");
  terminal.Feed("\033[?1049l");
  expect(!terminal.Frame().alternate_screen &&
             row(terminal.Frame(), 0) == U"hello",
         "alternate screen destroyed the primary screen");
  terminal.Reset();
  const std::string unicode = "Привет e\xcc\x81 界";
  for (const char byte : unicode)
    terminal.Feed(std::string_view(&byte, 1));
  frame = terminal.Frame();
  expect(frame.cells.at(0).text == U"П" && frame.cells.at(7).text == U"é" &&
             frame.cells.at(9).text == U"界" && frame.cells.at(9).width == 2,
         "split UTF-8, combining marks or wide glyphs differ");
  terminal.Reset();
  terminal.Feed("\033[?25l");
  expect(!terminal.Frame().cursor_visible, "cursor visibility was ignored");
  terminal.Feed("\033[?25h\033[6n");
  expect(terminal.TakeOutput() == "\033[1;1R",
         "cursor query did not produce a VT reply");
  expect(terminal.TakeOutput().empty(), "terminal reply was emitted twice");
  terminal.Key(TerminalKey::Up);
  terminal.Text(U'c', TerminalControl);
  terminal.Text(U'я');
  expect(terminal.TakeOutput() == "\033[A\003я",
         "keys or Unicode input encoding differs");
  terminal.Feed("\033[?1h");
  terminal.Key(TerminalKey::Up);
  expect(terminal.TakeOutput() == "\033OA",
         "application cursor key mode was ignored");
  terminal.Feed("\033[?2004h");
  terminal.Paste(U"echo Привет\n");
  expect(terminal.TakeOutput() == "\033[200~echo Привет\n\033[201~",
         "bracketed paste protocol differs");
  terminal.Feed("\033]52;c;SGVsbG8=\007\033]52;c;?\007");
  expect(terminal.TakeOutput().empty(),
         "process output obtained clipboard authority");
  terminal.Reset();
  terminal.Resize(3, 8);
  terminal.Feed("one\r\ntwo\r\nthree\r\nfour\r\n");
  expect(terminal.HistorySize() == 2 &&
             terminal.HistoryLine(0).at(0).text == U"o",
         "scrollback did not retain displaced rows");
  terminal.Resize(6, 8);
  expect(terminal.Frame().rows == 6 && row(terminal.Frame(), 0) == U"one",
         "resize did not restore scrollback");
  terminal.Feed("\033[3J");
  expect(terminal.HistorySize() == 0, "scrollback clear was ignored");
  std::cout << "native VT screen checks: " << checks << " PASS\n";
}
