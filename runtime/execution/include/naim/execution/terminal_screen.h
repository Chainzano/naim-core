#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace naim::execution {
inline constexpr std::size_t kTerminalHistoryLines = 2000;

struct TerminalColor {
  std::uint8_t red = 0, green = 0, blue = 0;
};
struct TerminalCell {
  std::u32string text;
  int width = 1;
  TerminalColor foreground, background;
  bool bold = false, italic = false, underline = false;
  bool strike = false, conceal = false;
};
struct TerminalFrame {
  int rows = 0, columns = 0;
  int cursor_row = 0, cursor_column = 0;
  bool cursor_visible = true;
  bool alternate_screen = false;
  bool mouse_tracking = false;
  std::vector<TerminalCell> cells;
};

enum class TerminalKey {
  Enter,
  Tab,
  Backspace,
  Escape,
  Up,
  Down,
  Left,
  Right,
  Insert,
  Delete,
  Home,
  End,
  PageUp,
  PageDown,
  F1,
  F2,
  F3,
  F4,
  F5,
  F6,
  F7,
  F8,
  F9,
  F10,
  F11,
  F12
};
enum TerminalModifier {
  TerminalShift = 1,
  TerminalAlt = 2,
  TerminalControl = 4
};

// Call on one owner thread. Protocol input, key encoding and display state all
// use libvterm. The view does not interpret escape sequences itself.
class TerminalScreen final {
public:
  TerminalScreen(int rows, int columns);
  ~TerminalScreen();
  TerminalScreen(const TerminalScreen &) = delete;
  TerminalScreen &operator=(const TerminalScreen &) = delete;

  void Feed(std::string_view bytes);
  void Resize(int rows, int columns);
  void Reset();
  TerminalFrame Frame() const;
  std::string TakeOutput();
  void Key(TerminalKey key, int modifiers = 0);
  void Text(char32_t character, int modifiers = 0);
  void Paste(std::u32string_view text);
  void MouseMove(int row, int column, int modifiers = 0);
  void MouseButton(int button, bool pressed, int modifiers = 0);
  void Focus(bool focused);
  std::size_t HistorySize() const;
  std::vector<TerminalCell> HistoryLine(std::size_t index) const;

private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace naim::execution
